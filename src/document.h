#pragma once

#include <QColor>
#include <QHash>
#include <QImage>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QRectF>
#include <QSizeF>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QUndoStack>

#include <atomic>
#include <optional>

#include <memory>

namespace Poppler {
class Document;
class FormField;
class Page;
}

class ScriptHost;

// One annotation, as plain data. All geometry is normalised to the page:
// (0,0) is the top-left corner, (1,1) the bottom-right.
struct AnnotationData {
    enum class Kind { Highlight, Underline, StrikeOut, Squiggly, Note, Text, Ink };

    QString id; // unique within the document
    int page = 0;
    Kind kind = Kind::Highlight;
    QColor color; // marker / icon / text colour
    QRectF boundary;
    QList<QRectF> rects; // markup kinds: one rectangle per line of text
    QString contents; // the comment, or the text of a Text annotation
    double fontSize = 12; // Text only, in points
    QList<QList<QPointF>> paths; // Ink only: the pen strokes
    double width = 1; // Ink only: pen width in points

    bool isMarkup() const { return kind != Kind::Note && kind != Kind::Text && kind != Kind::Ink; }
    bool operator==(const AnnotationData &) const = default;
};

struct TextChar {
    QRectF rect; // normalised
    QString text;
    int word = 0;
    bool spaceAfter = false;
    bool breakAfter = false; // last character of a line
};
using PageText = QList<TextChar>;

// A clickable area on a page, as the PDF defines it.
struct LinkData {
    enum class Kind {
        Goto, // a place in this document
        Uri, // a web address or similar
        File, // a place in another PDF file
        Action, // a viewer command: first/previous/next/last page, back, forward
    };
    enum class Action { None, FirstPage, PreviousPage, NextPage, LastPage, Back, Forward };

    Kind kind = Kind::Goto;
    QRectF area; // normalised
    int page = -1; // Goto, File: target page, 0-based (-1: not given)
    double left = -1; // Goto: target position on that page, normalised;
    double top = -1; //       negative if the link leaves it open
    QString target; // Uri: the address; File: the file name as written in the PDF
    Action action = Action::None;
};

// A form field widget that runs JavaScript when clicked.
struct WidgetData {
    QString name; // the field's fully qualified name
    int id = 0; // unique within the document
    QRectF area; // normalised
    bool visible = true;
    QString tip; // the field's description, if any
    QString mouseDown; // scripts run on pressing and releasing the button
    QString mouseUp; //   over it; either may be empty
};

// A loaded PDF. One instance is shared by every view showing the same file.
// Lives on the GUI thread; render() may be called from any thread. Every
// annotation change goes through the undo stack, whose clean state is the
// document's "modified" flag.
class Document : public QObject
{
    Q_OBJECT

public:
    enum class LoadStatus { Ok, Locked, Failed };

    static std::shared_ptr<Document> load(const QString &path, const QString &password, LoadStatus *status);

    ~Document() override;

    QString path() const { return m_path; }
    QString fileName() const;
    int pageCount() const { return m_pageCount.load(); } // thread-safe
    QSizeF pageSize(int page) const { return m_sizes.at(page); } // in points

    // Renders a page into an image of exactly pixelSize, or only `region`
    // (pixels within that image) of it. Thread-safe.
    QImage render(int page, QSize pixelSize, const QRect &region = QRect());

    // Text and annotations of a page. These load on demand and may wait for a
    // render in progress; the cached*() variants never block and return null
    // until the data is available (rendering a page also loads both).
    std::shared_ptr<const PageText> pageText(int page);
    std::shared_ptr<const PageText> cachedPageText(int page) const;
    QList<AnnotationData> annotations(int page);
    bool cachedAnnotations(int page, QList<AnnotationData> *out) const;
    QList<LinkData> links(int page);
    bool cachedLinks(int page, QList<LinkData> *out) const;

    // Widgets with click scripts, topmost last. Like links: loaded with the
    // page, cachedWidgets() never blocks.
    QList<WidgetData> widgets(int page);
    bool cachedWidgets(int page, QList<WidgetData> *out) const;
    // The scripts to run when a page comes into view and when it leaves;
    // false until the page has been loaded.
    bool cachedPageScripts(int page, QStringList *open, QStringList *close) const;

    // --- what document scripts work with (GUI thread) ---
    // Whether the file has scripts or form fields at all: the script host
    // exists only then, and is null otherwise.
    bool hasScripts() const { return m_hasScripts; }
    ScriptHost *scriptHost();
    QStringList documentScripts(); // the document-level ones, run first
    struct FieldInfo {
        QString type; // as Acrobat names it: "button", "text", ...
        int page = 0;
        QRectF area; // normalised, of the first widget
        bool visible = true;
        QString value; // text fields only
        QString tip;
    };
    std::optional<FieldInfo> field(const QString &name);
    // Shows or hides every widget of a field. This is not an edit: it is
    // not undone, does not make the document modified and is never saved.
    bool setFieldVisible(const QString &name, bool visible);
    // Puts every field back as the file has it.
    void resetFields();

    // Where `text` occurs on a page. Each match is one normalised rectangle,
    // or two when it runs over a line end (hyphenated words). Thread-safe.
    QList<QList<QRectF>> search(int page, const QString &text, bool caseSensitive);

    // Undoable edits. addAnnotation() returns the new annotation's id.
    QString addAnnotation(AnnotationData data);
    void removeAnnotation(int page, const QString &id);
    void updateAnnotation(const AnnotationData &data);
    // Several at once, undone as one step. Items are (page, id).
    void removeAnnotations(const QList<QPair<int, QString>> &items);
    void updateAnnotations(const QList<AnnotationData> &list);

    QUndoStack *undoStack() { return &m_undo; }
    bool isModified() const { return !m_undo.isClean(); }

    // Page lists are 0-based, ascending and without duplicates. Both write
    // the document with all unsaved changes first.
    // Writes the given pages to a new file; the document stays as it is.
    bool extractPages(const QList<int> &pages, const QString &path, QString *error);
    // Removes the given pages, as one undoable step. Not all of them.
    bool removePages(const QList<int> &pages, QString *error);
    // Turns pages by `degrees` (a multiple of 90, positive is clockwise), as
    // one undoable step.
    bool rotatePages(const QList<int> &pages, int degrees, QString *error);
    // Deletes the text under `rects` (normalised) on a page from the PDF
    // itself, as one undoable step. Everything else stays where it is.
    bool removeText(int page, const QList<QRectF> &rects, QString *error);
    // Parses "1-3, 5, 8-" (1-based, "8-" runs to the end) into a page list.
    static std::optional<QList<int>> parsePageRanges(const QString &text, int pageCount, QString *error);
    // The inverse, for display: 0-based pages to "1-3, 5".
    static QString formatPageRanges(const QList<int> &pages);

    // Writes the document including all changes. Saving to the current path
    // replaces the file atomically; another path makes that the document's path.
    bool save(const QString &path, QString *error);

    static QString textFontFamily();

Q_SIGNALS:
    void pageChanged(int page); // the page must be re-rendered
    void modifiedChanged(bool modified);
    void pathChanged();
    // The pages were replaced (removed, or such a removal undone): page
    // numbers, sizes and everything cached per page are no longer valid.
    void pagesChanged();
    // A script showed or hid something there (normalised): that part of the
    // page must be re-rendered.
    void areaChanged(int page, const QRectF &area);

private:
    friend class AnnotationCommand;
    friend class PagesCommand;
    Document();

    void applyAdd(const AnnotationData &data);
    void applyRemove(int page, const QString &id);
    void applyUpdate(const AnnotationData &data);
    bool writeTo(const QString &path, QString *error); // the current state, with changes
    QString workFile(); // a new path in this document's scratch directory
    bool loadPages(const QString &path); // swaps in another file's pages
    void refreshAnnotations(int page, const Poppler::Page &p); // m_mutex held
    void primeCaches(int page, const Poppler::Page &p); // m_mutex held
    struct PageForms {
        QList<WidgetData> widgets;
        QStringList open, close;
    };
    PageForms readForms(const Poppler::Page &p); // m_mutex held
    struct FieldWidget {
        int page;
        std::shared_ptr<Poppler::FormField> field;
    };
    const QList<FieldWidget> &fieldWidgets(const QString &name); // m_mutex held

    QString m_path;
    QString m_password;
    std::atomic<int> m_pageCount = 0;
    std::unique_ptr<QTemporaryDir> m_work; // snapshots behind page removals
    int m_workCounter = 0;
    std::unique_ptr<Poppler::Document> m_doc;
    QList<QSizeF> m_sizes; // changed on the GUI thread under m_mutex; workers read it under m_mutex
    QMutex m_mutex; // guards every use of m_doc

    mutable QMutex m_cacheMutex;
    QHash<int, std::shared_ptr<const PageText>> m_text;
    QHash<int, QList<AnnotationData>> m_annots;
    QHash<int, QList<LinkData>> m_links;
    QHash<int, PageForms> m_forms;

    // Fields for scripts: every widget by field name, built on first use,
    // and how the file has each widget a script showed or hid (by id).
    bool m_hasScripts = false;
    bool m_fieldsIndexed = false;
    QHash<QString, QList<FieldWidget>> m_fields;
    struct Shown {
        FieldWidget widget;
        bool inFile; // whether the file shows it
    };
    QHash<int, Shown> m_fileVisibility;
    std::unique_ptr<ScriptHost> m_scripts;

    QUndoStack m_undo;
};
