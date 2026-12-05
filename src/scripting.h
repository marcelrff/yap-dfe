#pragma once

#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>

#include <functional>
#include <memory>

class Document;
class QJSEngine;
class QJSValue;
class QTimer;
class QUrl;
class QWidget;
struct WidgetData;

class ScriptBridge;

// Runs the JavaScript in one document, as Acrobat would: the document-level
// scripts first, then page open/close scripts as pages come into and go out
// of view, and field scripts on clicks. Enough of Acrobat's API is there for
// animations made with the LaTeX animate package: fields that scripts show
// and hide, timers, alerts and page navigation.
//
// Scripts run in an engine that has nothing but plain JavaScript and that API:
// no files, no network, no Qt. One that runs for too long is stopped, and the
// document's scripts with it. Opening web pages is only allowed in answer to a
// click. What scripts do to fields is never saved.
class ScriptHost : public QObject
{
    Q_OBJECT

public:
    explicit ScriptHost(Document *doc);
    ~ScriptHost() override;

    // Whether documents may run scripts at all (View ▸ Run Document Scripts).
    // Turning it off stops every document's scripts and puts its fields back
    // as the file has them.
    static bool enabled();
    static void setEnabled(bool on);

    // Each view says which pages it shows (none while it is hidden) and which
    // one is current. A page's open scripts run when the first view shows it,
    // its close scripts once no view does any more.
    void setVisiblePages(QWidget *view, const QSet<int> &pages, int current);
    void removeView(QWidget *view);

    // A click on a widget, in a view: the button went down / came up over it.
    void mouseDown(QWidget *view, const WidgetData &widget, Qt::KeyboardModifiers modifiers);
    void mouseUp(QWidget *view, const WidgetData &widget, Qt::KeyboardModifiers modifiers);

    // The document's pages were replaced: start over, like a fresh open.
    void reset();

    // Whether scripts were stopped for running too long.
    bool isStopped() const { return m_stopped; }

    // Shows a script's alert without blocking; returns the window shown, if
    // any, and no further alerts are shown while it is open. Replaceable so
    // tests can see the messages.
    static std::function<QWidget *(QWidget *parent, const QString &title, const QString &message)> alertHandler;
    // How long one script may run before it is stopped.
    static int timeLimitMs;

Q_SIGNALS:
    // A script asks `view` (the one last used) to show a page or open a URL.
    // Handle urlRequested queued: opening may ask the user, and the script
    // must not run on (with the clock ticking) while that dialog is up.
    void pageRequested(QWidget *view, int page);
    void urlRequested(QWidget *view, const QUrl &url);

private:
    friend class ScriptBridge;

    bool ensureEngine();
    void stop(); // drops the engine and every timer
    void update(); // runs the open/close scripts the views' pages call for
    void runPageScripts(int page, bool open);
    void click(QWidget *view, const WidgetData &widget, const QString &code, const QString &name, Qt::KeyboardModifiers modifiers);
    void execute(std::function<QJSValue()> work);
    void fireTimer(int id);

    // for the bridge
    int startTimer(double ms, bool repeat);
    void stopTimer(int id);
    void alert(const QString &message);
    void launchUrl(const QString &url);
    void goToPage(int page);
    int currentPage() const { return m_currentPage; }

    Document *m_doc;
    std::unique_ptr<ScriptBridge> m_bridge; // outlives the engine, which refers to it
    std::unique_ptr<QJSEngine> m_engine;
    QHash<QWidget *, QSet<int>> m_views;
    QPointer<QWidget> m_view; // where navigation and alerts go
    int m_currentPage = 0;
    QSet<int> m_open; // pages whose open scripts have run
    QHash<int, QTimer *> m_timers;
    int m_nextTimer = 1;
    QPointer<QWidget> m_alert;
    QList<std::function<QJSValue()>> m_queue; // work that came up while a script ran
    bool m_running = false;
    bool m_clicked = false; // the script running answers a click
    bool m_stopped = false;
    QSet<QString> m_reported; // errors already warned about
};
