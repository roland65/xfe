#ifndef WRITEWINDOW_H
#define WRITEWINDOW_H

#include <memory>
#include <vector>

#include "InputDialog.h"


class WriteWindow;
class WriteText;
class XFileWrite;

// Undo record for text fragment
class FXTextCommand : public FXCommand
{
    FXDECLARE_ABSTRACT(FXTextCommand)
protected:
    FXText* text = NULL;                        // Text widget
    char* buffer = NULL;                        // Character buffer
    int pos = 0;                                // Character position
    int ndel = 0;                               // Deleted characters
    int nins = 0;                               // Inserted characters
public:
    FXTextCommand(FXText* txt, int p, int nd, int ni) : text(txt), buffer(NULL), pos(p), ndel(nd), nins(ni)
    {
    }
    virtual FXuint size() const;

    virtual ~FXTextCommand()
    {
        FXFREE(&buffer);
    }
};


// Insert command
class FXTextInsert : public FXTextCommand
{
    FXDECLARE_ABSTRACT(FXTextInsert)
public:
    FXTextInsert(FXText* txt, int p, int ni, const char* ins);
    virtual FXString undoName() const
    {
        return "Undo insert";
    }

    virtual FXString redoName() const
    {
        return "Redo insert";
    }

    virtual void undo();
    virtual void redo();
};


// Delete command
class FXTextDelete : public FXTextCommand
{
    FXDECLARE_ABSTRACT(FXTextDelete)
public:
    FXTextDelete(FXText* txt, int p, int nd, const char* del);
    virtual FXString undoName() const
    {
        return "Undo delete";
    }

    virtual FXString redoName() const
    {
        return "Redo delete";
    }

    virtual void undo();
    virtual void redo();
};


// Replace command
class FXTextReplace : public FXTextCommand
{
    FXDECLARE_ABSTRACT(FXTextReplace)
public:
    FXTextReplace(FXText* txt, int p, int nd, int ni, const char* del, const char* ins);
    virtual FXString undoName() const
    {
        return "Undo replace";
    }

    virtual FXString redoName() const
    {
        return "Redo replace";
    }

    virtual void undo();
    virtual void redo();
};


class Preferences : public DialogBox
{
    FXDECLARE(Preferences)
protected:
    FXTextField* wrapmargin = NULL;
    FXString wrapmargin_prev;
    FXTextField* tabsize = NULL;
    FXString tabsize_prev;
    FXCheckButton* stripcr = NULL;
    FXbool stripcr_prev = false;
    FXText* editor = NULL;
    WriteWindow* editwin = NULL;
    FXColor textcolor_prev = FXRGB(0, 0, 0);
    FXColor backcolor_prev = FXRGB(0, 0, 0);
    FXColor seltextcolor_prev = FXRGB(0, 0, 0);
    FXColor selbackcolor_prev = FXRGB(0, 0, 0);
    FXColor hilitetextcolor_prev = FXRGB(0, 0, 0);
    FXColor hilitebackcolor_prev = FXRGB(0, 0, 0);
    FXColor cursorcolor_prev = FXRGB(0, 0, 0);
    FXColor barcolor_prev = FXRGB(0, 0, 0);
    FXColor numbercolor_prev = FXRGB(0, 0, 0);
private:
    Preferences()
    {
    }
    Preferences(const Preferences&);
    Preferences& operator=(const Preferences&);

public:
    enum
    {
        ID_ACCEPT=DialogBox::ID_LAST,
        ID_CANCEL,
        ID_TEXT_BACK,
        ID_TEXT_FORE,
        ID_TEXT_SELBACK,
        ID_TEXT_SELFORE,
        ID_TEXT_HILITEBACK,
        ID_TEXT_HILITEFORE,
        ID_TEXT_CURSOR,
        ID_TEXT_NUMBACK,
        ID_TEXT_NUMFORE,
        ID_ZOOM_OUT,
        ID_ZOOM_IN,
        ID_ZOOM_RESET,
        ID_LAST
    };
public:

    // Create preferences dialog
    Preferences(WriteWindow* owner);

    // Owner is text window
    XFileWrite* getApp() const
    {
        return (XFileWrite*)DialogBox::getApp();
    }

    FXuint execute(FXuint);
  long onCmdCancel(FXObject*, FXSelector, void*);
  long onCmdAccept(FXObject*, FXSelector, void*);
  long onCmdTextBackColor(FXObject*, FXSelector, void*);
  long onUpdTextBackColor(FXObject*, FXSelector, void*);
  long onCmdTextForeColor(FXObject*, FXSelector, void*);
  long onUpdTextForeColor(FXObject*, FXSelector, void*);
  long onCmdTextSelBackColor(FXObject*, FXSelector, void*);
  long onUpdTextSelBackColor(FXObject*, FXSelector, void*);
  long onCmdTextSelForeColor(FXObject*, FXSelector, void*);
  long onUpdTextSelForeColor(FXObject*, FXSelector, void*);
  long onCmdTextHiliteBackColor(FXObject*, FXSelector, void*);
  long onUpdTextHiliteBackColor(FXObject*, FXSelector, void*);
  long onCmdTextHiliteForeColor(FXObject*, FXSelector, void*);
  long onUpdTextHiliteForeColor(FXObject*, FXSelector, void*);
  long onCmdTextCursorColor(FXObject*, FXSelector, void*);
  long onUpdTextCursorColor(FXObject*, FXSelector, void*);
  long onCmdTextBarColor(FXObject*, FXSelector, void*);
  long onUpdTextBarColor(FXObject*, FXSelector, void*);
  long onCmdTextNumberColor(FXObject*, FXSelector, void*);
  long onUpdTextNumberColor(FXObject*, FXSelector, void*);
};

// Editor main window
class WriteWindow : public FXMainWindow
{
    FXDECLARE(WriteWindow)
protected:
    FXToolBarShell* dragshell = NULL;                     // Shell for floating toolbar
    FXMenuPane* filemenu = NULL;                          // File menu
    FXMenuPane* editmenu = NULL;                          // Edit menu
    FXMenuPane* searchmenu = NULL;                        // Search menu
    FXMenuPane* prefsmenu = NULL;                         // Preferences menu
    FXMenuPane* viewmenu = NULL;                          // View menu
    FXMenuPane* tabsmenu = NULL;                        // Tabs menu
    FXMenuPane* helpmenu = NULL;                          // Help menu
    FXMenuPane* popupmenu = NULL;                         // Popup menu
    FXHorizontalFrame* undoredoblock = NULL;              // Undo/redo block on status line
    FXText* editor = NULL;                                // Multiline text widget
    FXMenuBar* menubar = NULL;                            // Menu bar
    FXToolBar* toolbar = NULL;                            // Tool bar
    FXStatusBar* statusbar = NULL;                        // Status bar
    std::unique_ptr<FXFont> zoomFont;
    int textZoom = 100;
    FXFont* font = NULL;                                  // Text window font
    FXRecentFiles mrufiles;                               // Recent files list
    FXString searchpath;                                  // To search for files
    FXbool stripcr = false;                               // Strip carriage returns
    FXbool linesnum = false;                              // Lines numbering
    InputDialog* printdialog = NULL;
    FXSearchDialog* searchdialog = NULL;
    FXReplaceDialog* replacedialog = NULL;
    FXbool smoothscroll = false;
    FXuint ww = 0;                                        // Window width
    FXuint hh = 0;                                        // Window height
    FXButton* cut = NULL;                                 // Cut button
    FXButton* paste = NULL;                               // Paste button
    FXMenuCommand* cutmc = NULL;                          // Cut menu item
    FXMenuCommand* pastemc = NULL;                        // Paste menu item

    FXbool save_win_pos = false;                          // Save window position

    struct Document
    {
        FXTabItem* tab = NULL;
        WriteText* text = NULL;
        FXUndoList undo;
        FXString filename;
        FXTime filetime = 0;
        bool named = false;

        ~Document();
    };

    FXTabBook* tabbook = NULL;
    std::vector<std::unique_ptr<Document>> documents;
    Document* document = NULL;
    bool showStatusBar = true;
    bool closing = false;
    bool checkingFile = false;

    void loadConfig();
    void saveConfig();
    FXString unique() const;
    int findDocument(const FXString& file) const;
    Document& documentForEditor(FXObject* sender) const;
    void addDocument(const FXString& name, bool readOnly);
    void selectDocument(int index);
    void updateStatusBar();
    void removeDocument(int index);
    void updateTab(Document& doc);
    void checkFileChanged();
    void applyEditorPreferences();
    FXFont* baseTextFont() const;
    void applyTextFont();

    int backwardByContext(int pos) const;
    int forwardByContext(int pos) const;

protected:
    enum
    {
        MAXUNDOSIZE    = 1000000,                         // Don't let the undo buffer get out of hand
        KEEPUNDOSIZE   = 500000                           // When MAXUNDOSIZE was exceeded, trim down to this size
    };
private:
    WriteWindow()
    {
    }
    WriteWindow(const WriteWindow&);
    WriteWindow& operator=(const WriteWindow&);

public:
    long onUpdateTitle(FXObject*, FXSelector, void*);
    long onFocusIn(FXObject*, FXSelector, void*);
    long onCmdAbout(FXObject*, FXSelector, void*);
    long onSigHarvest(FXObject*, FXSelector, void*);

    // File management
    long onCmdNew(FXObject*, FXSelector, void*);
    long onCmdCloseTab(FXObject*, FXSelector, void*);
    long onCmdSelectTab(FXObject*, FXSelector, void*);
    long onCmdCycleTab(FXObject*, FXSelector, void*);
    long onKeyPress(FXObject*, FXSelector, void*);
    long onEditorKeyPress(FXObject*, FXSelector, void*);
    long onEditorCommand(FXObject*, FXSelector, void*);
    long onUndoCommand(FXObject*, FXSelector, void*);
    long onCmdOpen(FXObject*, FXSelector, void*);
    long onCmdOpenRecent(FXObject*, FXSelector, void*);
    long onCmdOpenSelected(FXObject*, FXSelector, void*);
    long onCmdSave(FXObject*, FXSelector, void*);
    long onUpdSave(FXObject*, FXSelector, void*);
    long onUpdDocument(FXObject*, FXSelector, void*);
    long onCmdStatusBar(FXObject*, FXSelector, void*);
    long onUpdStatusBar(FXObject*, FXSelector, void*);
    long onCmdSaveAs(FXObject*, FXSelector, void*);
    long onCmdFont(FXObject*, FXSelector, void*);
    long onCmdPrint(FXObject*, FXSelector, void*);
    long onUpdReadOnly(FXObject*, FXSelector, void*);

    // Text display
    long onCmdLineNumbers(FXObject*, FXSelector, void*);
    long onUpdLineNumbers(FXObject*, FXSelector, void*);
    long onCmdWrap(FXObject*, FXSelector, void*);
    long onUpdWrap(FXObject*, FXSelector, void*);
    long onCmdLinesNum(FXObject*, FXSelector, void*);
    long onUpdLinesNum(FXObject*, FXSelector, void*);

    // Text changes
    long onTextInserted(FXObject*, FXSelector, void*);
    long onTextReplaced(FXObject*, FXSelector, void*);
    long onTextDeleted(FXObject*, FXSelector, void*);
    long onTextRightMouse(FXObject*, FXSelector, void*);
    long onTextChanged(FXObject*, FXSelector, void*);
    long onEditDNDMotion(FXObject*, FXSelector, void*);
    long onEditDNDDrop(FXObject*, FXSelector, void*);

    // Miscellaneous
    long onUpdOverstrike(FXObject*, FXSelector, void*);
    long onUpdNumRows(FXObject*, FXSelector, void*);
    long onCmdCursorLine(FXObject*, FXSelector, void*);
    long onUpdCursorLine(FXObject*, FXSelector, void*);
    long onCmdMorePrefs(FXObject*, FXSelector, void*);
    long onCmdTabMenu(FXObject*, FXSelector, void*);
    long onUpdTabMenu(FXObject*, FXSelector, void*);
    long onCmdSearch(FXObject*, FXSelector, void*);
    long onCmdReplace(FXObject*, FXSelector, void*);
    long onCmdSearchSel(FXObject*, FXSelector, void*);
    long onCmdGotoLine(FXObject*, FXSelector, void*);
    long onCmdZoom(FXObject*, FXSelector, void*);
    long onUpdZoom(FXObject*, FXSelector, void*);

public:
    enum
    {
        ID_ABOUT=FXMainWindow::ID_LAST,
        ID_NEW,
        ID_OPEN,
        ID_OPEN_TREE,
        ID_OPEN_SELECTED,
        ID_OPEN_RECENT,
        ID_HARVEST,
        ID_SAVE,
        ID_SAVEAS,
        ID_FONT,
        ID_WINDOW,
        ID_PRINT,
        ID_TEXT_LINENUMS,
        ID_SEARCH,
        ID_REPLACE,
        ID_SEARCH_FORW_SEL,
        ID_SEARCH_BACK_SEL,
        ID_GOTO_LINE,
        ID_TOGGLE_WRAP,
        ID_TOGGLE_LINES_NUM,
        ID_TEXT,
        ID_INCLUDE_PATH,
        ID_OVERSTRIKE,
        ID_PREFERENCES,
        ID_NUM_ROWS,
        ID_CURSOR_LINE,
        ID_SELECT_TAB,
        ID_TOGGLE_STATUS_BAR,
        ID_CLOSE_TAB,
        ID_NEXT_TAB,
        ID_PREVIOUS_TAB,
        ID_TAB_1,
        ID_TAB_50 = ID_TAB_1 + 49,
        ID_EDITOR_FIRST,
        ID_EDITOR_LAST = ID_EDITOR_FIRST + FXText::ID_LAST - 1,
        ID_UNDO_FIRST,
        ID_UNDO_LAST = ID_UNDO_FIRST + FXUndoList::ID_LAST - 1,
        ID_ZOOM_OUT,
        ID_ZOOM_IN,
        ID_ZOOM_RESET,
        ID_LAST
    };
public:

    // Create new text window
    WriteWindow(XFileWrite* a, const FXString& file, const FXbool readonly);

    // Create window
    virtual void create();

    // Detach window
    virtual void detach();

    // Close the window, return true if actually closed
    virtual FXbool close(FXbool notify = false);

    // Return XFileWrite application
    XFileWrite* getApp() const
    {
        return (XFileWrite*)FXMainWindow::getApp();
    }

    // Return the active document's filename
    const FXString& getFilename() const
    {
        return document->filename;
    }

    // Obtain a pointer on the text widget
    FXText* getEditor() const
    {
        return editor;
    }

    // Get the value of the stripcr flag
    FXbool getStripcr() const
    {
        return stripcr;
    }

    // Set the value of the stripcr flag
    void setStripcr(FXbool val)
    {
        stripcr = val;
    }

    void setSmoothScroll(FXbool smooth)
    {
        smoothscroll = smooth;
    }

    // Is it modified
    FXbool isModified() const;

    // Open a file in a tab or select its existing tab
    FXbool openDocument(const FXString& file, bool readOnly);

    // Load text into the active document
    FXbool loadFile(const FXString& file);

    // Save text to file
    FXbool saveFile(const FXString& file);

    // Return true if changes have been saved
    FXbool saveChanges();

    // Visit given line
    void visitLine(int line);

    // Delete text window
    virtual ~WriteWindow();
};


#endif
