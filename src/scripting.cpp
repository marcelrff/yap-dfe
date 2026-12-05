#include "scripting.h"
#include "document.h"

#include <QApplication>
#include <QJSEngine>
#include <QLoggingCategory>
#include <QMessageBox>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <tuple>
#include <utility>

Q_LOGGING_CATEGORY(lcScripts, "yapdfe.scripts", QtWarningMsg)

namespace {
bool s_enabled = true;

QSet<ScriptHost *> &hosts()
{
    static QSet<ScriptHost *> set;
    return set;
}

// Interrupts the engine a script runs in once it has run for too long. All
// scripts run on the GUI thread, so one is watched at a time; should one
// script lead to another (in another document, say), the inner one is
// watched until it ends, then the outer one again, with its own deadline.
class Watchdog
{
public:
    static Watchdog &instance()
    {
        static Watchdog w;
        return w;
    }

    void arm(QJSEngine *engine, int ms)
    {
        std::lock_guard lock(m_mutex);
        if (m_engine) {
            m_outer.append({m_engine, m_deadline});
        }
        m_engine = engine;
        m_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        m_wake.notify_one();
    }

    void disarm()
    {
        std::lock_guard lock(m_mutex);
        if (m_outer.isEmpty()) {
            m_engine = nullptr;
        } else {
            std::tie(m_engine, m_deadline) = m_outer.takeLast();
            m_wake.notify_one();
        }
    }

    ~Watchdog()
    {
        {
            std::lock_guard lock(m_mutex);
            m_quit = true;
            m_wake.notify_one();
        }
        m_thread.join();
    }

private:
    Watchdog()
        : m_thread([this] { loop(); })
    {
    }

    void loop()
    {
        std::unique_lock lock(m_mutex);
        while (!m_quit) {
            if (!m_engine) {
                m_wake.wait(lock);
            } else if (m_wake.wait_until(lock, m_deadline) == std::cv_status::timeout && m_engine
                       && std::chrono::steady_clock::now() >= m_deadline) {
                m_engine->setInterrupted(true);
                m_engine = nullptr;
            }
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_wake;
    QJSEngine *m_engine = nullptr; // the one watched, if any
    std::chrono::steady_clock::time_point m_deadline;
    QList<std::pair<QJSEngine *, std::chrono::steady_clock::time_point>> m_outer; // to watch again after
    bool m_quit = false;
    std::thread m_thread;
};

// Acrobat's JavaScript API, as far as it goes here, on top of the bridge `b`;
// `g` is the global object, which is also the document (`this` in scripts).
const char *Prelude = R"JS(
(function (b, g) {
    var display = { visible: 0, hidden: 1, noPrint: 2, noView: 3 };

    function Field(name) { this.__name = name; }
    Field.prototype = {
        get name() { return this.__name; },
        get type() { return b.fieldInfo(this.__name).type; },
        get page() { return b.fieldInfo(this.__name).page; },
        get rect() { return b.fieldInfo(this.__name).rect; },
        get userName() { return b.fieldInfo(this.__name).tip; },
        get value() { return b.fieldInfo(this.__name).value; },
        set value(v) {},
        valueAsString: function () { return String(this.value); },
        get display() { return b.fieldInfo(this.__name).visible ? display.visible : display.hidden; },
        set display(d) { b.setFieldVisible(this.__name, d === display.visible || d === display.noPrint); },
        get hidden() { return !b.fieldInfo(this.__name).visible; },
        set hidden(h) { b.setFieldVisible(this.__name, !h); },
        setFocus: function () {}
    };

    // Promise callbacks run later, from the event loop, where the watchdog
    // cannot see them. Without the constructor there is no way to make one:
    // this engine has no async functions and no import().
    delete g.Promise;

    g.display = display;
    g.getField = function (name) {
        name = String(name);
        return b.hasField(name) ? new Field(name) : null;
    };
    g.getOCGs = function () { return null; };
    g.dirty = false;
    Object.defineProperty(g, 'numPages', { get: function () { return b.numPages(); } });
    Object.defineProperty(g, 'pageNum', {
        get: function () { return b.pageNum(); },
        set: function (n) { b.setPageNum(Number(n)); }
    });

    // Timers: the bridge only keeps time; what to run stays here.
    var timers = {};
    function schedule(code, ms, repeat) {
        var id = b.startTimer(Number(ms) || 0, repeat);
        timers[id] = code;
        return { __timer: id };
    }
    function cancel(t) {
        if (t && typeof t === 'object' && t.__timer !== undefined) {
            b.stopTimer(t.__timer);
            delete timers[t.__timer];
        }
    }
    Object.defineProperty(g, '__yapFire', { value: function (id, last) {
        var code = timers[id];
        if (last)
            delete timers[id];
        if (typeof code === 'function')
            code();
        else if (code !== undefined)
            (0, eval)(String(code));
    } });

    g.app = {
        viewerType: 'Reader',
        viewerVariation: 'Reader',
        viewerVersion: 10,
        platform: 'UNIX',
        language: 'ENU',
        focusRect: true,
        runtimeHighlight: false,
        fs: { isFullScreen: false },
        alert: function (msg) {
            if (msg && typeof msg === 'object')
                msg = msg.cMsg;
            b.alert(String(msg));
            return 1;
        },
        beep: function () { b.beep(); },
        setInterval: function (code, ms) { return schedule(code, ms, true); },
        setTimeOut: function (code, ms) { return schedule(code, ms, false); },
        clearInterval: cancel,
        clearTimeOut: cancel,
        launchURL: function (url) { b.launchUrl(String(url)); },
        execMenuItem: function (item) {
            switch (String(item)) {
            case 'FirstPage': g.pageNum = 0; break;
            case 'PrevPage': g.pageNum = b.pageNum() - 1; break;
            case 'NextPage': g.pageNum = b.pageNum() + 1; break;
            case 'LastPage': g.pageNum = b.numPages() - 1; break;
            }
        }
    };
    g.console = {
        println: function (m) { b.log(String(m)); },
        show: function () {},
        hide: function () {},
        clear: function () {}
    };
    g.event = {};
    Object.defineProperty(g, '__yapEvent', { value: function (name, type, target, shift, modifier) {
        g.event = {
            name: name,
            type: type,
            shift: shift,
            modifier: modifier,
            rc: true,
            targetName: target,
            target: target ? g.getField(target) : g
        };
    } });
})
)JS";
}

// What the prelude calls into. Every method is something a script may do.
class ScriptBridge : public QObject
{
    Q_OBJECT

public:
    explicit ScriptBridge(ScriptHost *host, Document *doc)
        : m_host(host)
        , m_doc(doc)
    {
    }

    Q_INVOKABLE bool hasField(const QString &name) { return m_doc->field(name).has_value(); }

    Q_INVOKABLE QVariantMap fieldInfo(const QString &name)
    {
        const std::optional<Document::FieldInfo> f = m_doc->field(name);
        if (!f) {
            return {};
        }
        // Acrobat gives the rectangle in points, from the bottom left.
        const QSizeF pt = m_doc->pageSize(f->page);
        const QVariantList rect{f->area.left() * pt.width(), (1 - f->area.top()) * pt.height(), f->area.right() * pt.width(),
                                (1 - f->area.bottom()) * pt.height()};
        return {{QStringLiteral("type"), f->type},
                {QStringLiteral("page"), f->page},
                {QStringLiteral("rect"), rect},
                {QStringLiteral("visible"), f->visible},
                {QStringLiteral("value"), f->value},
                {QStringLiteral("tip"), f->tip}};
    }

    Q_INVOKABLE void setFieldVisible(const QString &name, bool visible) { m_doc->setFieldVisible(name, visible); }
    Q_INVOKABLE int numPages() { return m_doc->pageCount(); }
    Q_INVOKABLE int pageNum() { return m_host->currentPage(); }
    Q_INVOKABLE void setPageNum(int page) { m_host->goToPage(page); }
    Q_INVOKABLE int startTimer(double ms, bool repeat) { return m_host->startTimer(ms, repeat); }
    Q_INVOKABLE void stopTimer(int id) { m_host->stopTimer(id); }
    Q_INVOKABLE void alert(const QString &message) { m_host->alert(message); }
    Q_INVOKABLE void beep() { QApplication::beep(); }
    Q_INVOKABLE void launchUrl(const QString &url) { m_host->launchUrl(url); }
    Q_INVOKABLE void log(const QString &message) { qCDebug(lcScripts, "%s: %s", qPrintable(m_doc->fileName()), qPrintable(message)); }

private:
    ScriptHost *m_host;
    Document *m_doc;
};

std::function<QWidget *(QWidget *, const QString &, const QString &)> ScriptHost::alertHandler = [](QWidget *parent, const QString &title,
                                                                                                    const QString &message) -> QWidget * {
    auto *box = new QMessageBox(QMessageBox::Information, title, message, QMessageBox::Ok, parent);
    box->setTextFormat(Qt::PlainText); // never let a document's text be read as HTML
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setWindowModality(Qt::NonModal);
    box->show();
    return box;
};

int ScriptHost::timeLimitMs = 2000;

ScriptHost::ScriptHost(Document *doc)
    : m_doc(doc)
    , m_bridge(std::make_unique<ScriptBridge>(this, doc))
{
    hosts().insert(this);
}

ScriptHost::~ScriptHost()
{
    hosts().remove(this);
    stop();
}

bool ScriptHost::enabled()
{
    return s_enabled;
}

void ScriptHost::setEnabled(bool on)
{
    if (on == s_enabled) {
        return;
    }
    s_enabled = on;
    for (ScriptHost *host : std::as_const(hosts())) {
        if (on) {
            host->update();
        } else {
            host->stop();
            host->m_open.clear();
            host->m_doc->resetFields();
        }
    }
}

void ScriptHost::stop()
{
    qDeleteAll(m_timers);
    m_timers.clear();
    m_queue.clear();
    m_engine.reset();
}

void ScriptHost::reset()
{
    stop();
    m_open.clear();
    m_views.clear();
}

bool ScriptHost::ensureEngine()
{
    if (m_engine) {
        return true;
    }
    if (!s_enabled || m_stopped) {
        return false;
    }
    // No extensions: plain JavaScript, plus what the prelude adds.
    m_engine = std::make_unique<QJSEngine>();
    QJSEngine::setObjectOwnership(m_bridge.get(), QJSEngine::CppOwnership);
    QJSValue setup = m_engine->evaluate(QString::fromUtf8(Prelude), QStringLiteral("yap-dfe"));
    setup = setup.call({m_engine->newQObject(m_bridge.get()), m_engine->globalObject()});
    if (setup.isError()) {
        qCWarning(lcScripts, "Script setup failed: %s", qPrintable(setup.toString()));
        m_engine.reset();
        return false;
    }
    for (const QString &code : m_doc->documentScripts()) {
        execute([this, code] {
            return m_engine->evaluate(code, m_doc->fileName());
        });
    }
    return m_engine != nullptr;
}

void ScriptHost::execute(std::function<QJSValue()> work)
{
    if (!m_engine) {
        return; // stopped since this was lined up
    }
    if (m_running) {
        // A script caused this (e.g. by going to another page): run it after.
        m_queue.append(std::move(work));
        return;
    }
    m_running = true;
    Watchdog::instance().arm(m_engine.get(), timeLimitMs);
    const QJSValue result = work();
    Watchdog::instance().disarm();
    m_running = false;

    if (m_engine && m_engine->isInterrupted()) {
        m_stopped = true;
        stop();
        alertHandler(m_view, m_doc->fileName(),
                     tr("A script in this document ran for too long and was stopped. Its scripts stay off until the document is opened again."));
        return;
    }
    if (result.isError()) {
        const QString message = result.toString();
        if (!m_reported.contains(message)) {
            m_reported.insert(message);
            qCWarning(lcScripts, "%s: %s", qPrintable(m_doc->fileName()), qPrintable(message));
        }
    }
    while (!m_queue.isEmpty() && m_engine) {
        execute(m_queue.takeFirst());
    }
}

void ScriptHost::setVisiblePages(QWidget *view, const QSet<int> &pages, int current)
{
    if (pages.isEmpty()) {
        m_views.remove(view);
        if (m_view == view) {
            m_view = m_views.isEmpty() ? nullptr : m_views.constBegin().key();
        }
    } else {
        m_views.insert(view, pages);
        if (m_view == view || !m_view) {
            m_currentPage = current;
            m_view = view;
        }
    }
    update();
}

void ScriptHost::removeView(QWidget *view)
{
    setVisiblePages(view, {}, 0);
}

void ScriptHost::update()
{
    if (!s_enabled || m_stopped) {
        return;
    }
    QSet<int> shown;
    for (const QSet<int> &pages : std::as_const(m_views)) {
        shown |= pages;
    }
    QList<int> closing(m_open.cbegin(), m_open.cend());
    closing.removeIf([&](int page) {
        return shown.contains(page);
    });
    QList<int> opening(shown.cbegin(), shown.cend());
    opening.removeIf([&](int page) {
        return m_open.contains(page);
    });
    std::sort(closing.begin(), closing.end());
    std::sort(opening.begin(), opening.end());
    for (const int page : std::as_const(closing)) {
        m_open.remove(page);
        runPageScripts(page, false);
    }
    for (const int page : std::as_const(opening)) {
        QStringList open, close;
        // A page counts as open once it is loaded; views report again then.
        if (m_doc->cachedPageScripts(page, &open, &close)) {
            m_open.insert(page);
            runPageScripts(page, true);
        }
    }
}

void ScriptHost::runPageScripts(int page, bool open)
{
    QStringList openScripts, closeScripts;
    if (!m_doc->cachedPageScripts(page, &openScripts, &closeScripts)) {
        return;
    }
    const QStringList &scripts = open ? openScripts : closeScripts;
    if (scripts.isEmpty() || !ensureEngine()) {
        return;
    }
    const QString name = open ? QStringLiteral("Open") : QStringLiteral("Close");
    for (const QString &code : scripts) {
        execute([this, code, name] {
            m_engine->globalObject().property(QStringLiteral("__yapEvent")).call({name, QStringLiteral("Page"), QString(), false, false});
            return m_engine->evaluate(code, m_doc->fileName());
        });
    }
}

void ScriptHost::mouseDown(QWidget *view, const WidgetData &widget, Qt::KeyboardModifiers modifiers)
{
    click(view, widget, widget.mouseDown, QStringLiteral("Mouse Down"), modifiers);
}

void ScriptHost::mouseUp(QWidget *view, const WidgetData &widget, Qt::KeyboardModifiers modifiers)
{
    click(view, widget, widget.mouseUp, QStringLiteral("Mouse Up"), modifiers);
}

void ScriptHost::click(QWidget *view, const WidgetData &widget, const QString &code, const QString &name, Qt::KeyboardModifiers modifiers)
{
    if (code.isEmpty() || !ensureEngine()) {
        return;
    }
    m_view = view;
    const bool shift = modifiers & Qt::ShiftModifier;
    const bool modifier = modifiers & Qt::ControlModifier;
    execute([this, code, name, widget, shift, modifier] {
        m_engine->globalObject().property(QStringLiteral("__yapEvent")).call({name, QStringLiteral("Field"), widget.name, shift, modifier});
        m_clicked = true;
        QJSValue result = m_engine->evaluate(code, m_doc->fileName());
        m_clicked = false;
        return result;
    });
}

int ScriptHost::startTimer(double ms, bool repeat)
{
    const int id = m_nextTimer++;
    auto *timer = new QTimer(this);
    timer->setTimerType(Qt::PreciseTimer);
    timer->setSingleShot(!repeat);
    // Even a busy animation must leave the viewer time to breathe.
    timer->setInterval(std::clamp(int(ms), 10, 24 * 3600 * 1000));
    connect(timer, &QTimer::timeout, this, [this, id] {
        fireTimer(id);
    });
    m_timers.insert(id, timer);
    timer->start();
    return id;
}

void ScriptHost::stopTimer(int id)
{
    if (QTimer *timer = m_timers.take(id)) {
        timer->deleteLater();
    }
}

void ScriptHost::fireTimer(int id)
{
    QTimer *timer = m_timers.value(id);
    if (!timer || !m_engine) {
        return;
    }
    const bool last = timer->isSingleShot();
    if (last) {
        stopTimer(id);
    }
    execute([this, id, last] {
        return m_engine->globalObject().property(QStringLiteral("__yapFire")).call({id, last});
    });
}

void ScriptHost::alert(const QString &message)
{
    // One at a time: a script cannot bury the window in them.
    if (!m_alert) {
        m_alert = alertHandler(m_view, m_doc->fileName(), message);
    }
}

void ScriptHost::launchUrl(const QString &text)
{
    if (!m_clicked) {
        return; // only in answer to a click
    }
    QUrl url(text);
    if (url.scheme().isEmpty()) {
        url = QUrl::fromUserInput(text);
    }
    if (url.isValid()) {
        Q_EMIT urlRequested(m_view, url);
    }
}

void ScriptHost::goToPage(int page)
{
    if (page >= 0 && page < m_doc->pageCount()) {
        Q_EMIT pageRequested(m_view, page);
    }
}

#include "scripting.moc"
