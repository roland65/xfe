#ifndef DIRLIST_H
#define DIRLIST_H

#include "xfeutils.h"

struct FileAssoc;
class FileDict;
class DirList;

// Tree item
class FXAPI TreeItem : public FXTreeItem
{
    FXDECLARE(TreeItem)
    friend class DirList;
protected:
    TreeItem()
    {
    }
public:
    // Constructor
    TreeItem(const FXString& text, FXIcon* oi = NULL, FXIcon* ci = NULL, void* ptr = NULL) :
        FXTreeItem(text, oi, ci, ptr)
    {
    }
};

// Directory item
class FXAPI DirItem : public FXTreeItem
{
    FXDECLARE(DirItem)
    friend class DirList;
protected:
    mutable FilenameSortKey nameSortKey;
    FileAssoc* assoc = NULL;                        // File association
    DirItem* link = NULL;                           // Link to next item
    DirItem* list = NULL;                           // List of child items
    FXulong size = 0;                               // File size (if a file)
    FXTime date = 0;                                // Time of item
    FXTime hiddenfiledate = 0;                      // Time of the .hidden file inside this folder
    FXString tdata;                                 // Tooltip data
protected:
    DirItem()
    {
    }
protected:
    enum
    {
        FOLDER        = 512,                        // Directory item
        EXECUTABLE    = 1024,                       // Executable item
        SYMLINK       = 2048,                       // Symbolic linked item
        CHARDEV       = 4096,                       // Character special item
        BLOCKDEV      = 8192,                       // Block special item
        FIFO          = 16384,                      // FIFO item
        SOCK          = 32768                       // Socket item
    };
public:
    // Constructor
    DirItem(const FXString& text, FXIcon* oi = NULL, FXIcon* ci = NULL, void* ptr = NULL) :
        FXTreeItem(text, oi, ci, ptr), assoc(NULL), link(NULL), list(NULL), size(0), date(0)
    {
        state = HASITEMS;
        tdata = "";
    }

    FXbool isDirectory() const
    {
        return (state & FOLDER) != 0;
    }

    FXbool isExecutable() const
    {
        return (state & EXECUTABLE) != 0;
    }

    FXbool isSymlink() const
    {
        return (state & SYMLINK) != 0;
    }

    FXbool isChardev() const
    {
        return (state & CHARDEV) != 0;
    }

    FXbool isBlockdev() const
    {
        return (state & BLOCKDEV) != 0;
    }

    FXbool isFifo() const
    {
        return (state & FIFO) != 0;
    }

    FXbool isSocket() const
    {
        return (state & SOCK) != 0;
    }

    FileAssoc* getAssoc() const
    {
        return assoc;
    }

    FXulong getSize() const
    {
        return size;
    }

    FXTime getDate() const
    {
        return date;
    }

    FXString getTooltipData() const
    {
        if (getData() != NULL)
        {
            return tdata;
        }
        else
        {
            return "";
        }
    }
};


// Directory tree List
class FXAPI DirList : public FXTreeList
{
    FXDECLARE(DirList)
protected:
    TreeItem* prevSelItem = NULL;
    DirItem* list = NULL;                                       // Root item list
    FileDict* associations = NULL;                              // Association table
    FXString dropdirectory;                                     // Drop directory
    FXDragAction dropaction;                                    // Drop action
    FXString dragfiles;                                         // Dragged files
    FXString pattern;                                           // Pattern of file names
    FXuint matchmode = 0;                                       // File wildcard match mode
    FXuint counter = 0;                                         // Refresh counter
    FXString trashfileslocation;                                // Location of the trash files directory
    FXString trashinfolocation;                                 // Location of the trash info directory
    FXWindow* focuswindow = NULL;                               // Window used to test focus

    FXbool file_tooltips = true;                                // File tooltips

    FXbool naturalsort = true;

protected:
    DirList()
    {
    }
    virtual TreeItem* createItem(const FXString& text, FXIcon* oi, FXIcon* ci, void* ptr);
    TreeItem* getitem(char* pathname);
    void listRootItems();
    void listChildItems(DirItem* par);

private:
    DirList(const DirList&);
    DirList& operator=(const DirList&);

public:
    long onKeyPress(FXObject*, FXSelector, void*);
    long onCmdRefresh(FXObject*, FXSelector, void*);
    long onCmdRefreshTimer(FXObject*, FXSelector, void*);
#if defined(linux)
    long onMtdevicesRefresh(FXObject*, FXSelector, void*);
    long onUpdevicesRefresh(FXObject*, FXSelector, void*);
#endif
    long onExpandTimer(FXObject*, FXSelector, void*);
    long onBeginDrag(FXObject*, FXSelector, void*);
    long onEndDrag(FXObject*, FXSelector, void*);
    long onDragged(FXObject*, FXSelector, void*);
    long onDNDEnter(FXObject*, FXSelector, void*);
    long onDNDLeave(FXObject*, FXSelector, void*);
    long onDNDMotion(FXObject*, FXSelector, void*);
    long onDNDDrop(FXObject*, FXSelector, void*);
    long onDNDRequest(FXObject*, FXSelector, void*);
    long onOpened(FXObject*, FXSelector, void*);
    long onClosed(FXObject*, FXSelector, void*);
    long onExpanded(FXObject*, FXSelector, void*);
    long onCollapsed(FXObject*, FXSelector, void*);
    long onCmdToggleHidden(FXObject*, FXSelector, void*);
    long onUpdToggleHidden(FXObject*, FXSelector, void*);
    long onCmdShowHidden(FXObject*, FXSelector, void*);
    long onUpdShowHidden(FXObject*, FXSelector, void*);
    long onCmdHideHidden(FXObject*, FXSelector, void*);
    long onUpdHideHidden(FXObject*, FXSelector, void*);
    long onCmdToggleFiles(FXObject*, FXSelector, void*);
    long onUpdToggleFiles(FXObject*, FXSelector, void*);
    long onCmdShowFiles(FXObject*, FXSelector, void*);
    long onUpdShowFiles(FXObject*, FXSelector, void*);
    long onCmdHideFiles(FXObject*, FXSelector, void*);
    long onUpdHideFiles(FXObject*, FXSelector, void*);
    long onCmdSetPattern(FXObject*, FXSelector, void*);
    long onUpdSetPattern(FXObject*, FXSelector, void*);
    long onCmdSortReverse(FXObject*, FXSelector, void*);
    long onUpdSortReverse(FXObject*, FXSelector, void*);
    long onCmdSortNatural(FXObject*, FXSelector, void*);
    long onUpdSortNatural(FXObject*, FXSelector, void*);
    long onCmdSortCase(FXObject*, FXSelector, void*);
    long onUpdSortCase(FXObject*, FXSelector, void*);
    long onCmdDragCopy(FXObject*, FXSelector, void*);
    long onCmdDragMove(FXObject*, FXSelector, void*);
    long onCmdDragLink(FXObject*, FXSelector, void*);
    long onCmdDragReject(FXObject*, FXSelector, void*);
    long onUpdRefreshTimers(FXObject*, FXSelector, void*);

public:
    static int compareItem(const FXTreeItem*, const FXTreeItem*, FXbool, FXbool, FXbool);
    static int ascending(const FXTreeItem*, const FXTreeItem*);
    static int descending(const FXTreeItem*, const FXTreeItem*);
    static int ascendingCase(const FXTreeItem*, const FXTreeItem*);
    static int descendingCase(const FXTreeItem*, const FXTreeItem*);
    static int ascendingNatural(const FXTreeItem*, const FXTreeItem*);
    static int descendingNatural(const FXTreeItem*, const FXTreeItem*);
    static int ascendingCaseNatural(const FXTreeItem*, const FXTreeItem*);
    static int descendingCaseNatural(const FXTreeItem*, const FXTreeItem*);

public:
    enum
    {
        ID_REFRESH_TIMER=FXTreeList::ID_LAST,
        ID_SHOW_FILES,
        ID_HIDE_FILES,
        ID_TOGGLE_FILES,
        ID_SHOW_HIDDEN,
        ID_HIDE_HIDDEN,
        ID_TOGGLE_HIDDEN,
        ID_SET_PATTERN,
        ID_SORT_REVERSE,
        ID_SORT_NATURAL,
        ID_SORT_CASE,
        ID_EXPAND_TIMER,
#if defined(linux)
        ID_UPDEVICES_REFRESH,
        ID_MTDEVICES_REFRESH,
#endif
        ID_DRAG_COPY,
        ID_DRAG_MOVE,
        ID_DRAG_LINK,
        ID_DRAG_REJECT,
        ID_REFRESH,
        ID_LAST
    };
public:

    // Construct a directory list
    DirList(FXWindow* focuswin, FXComposite* p, FXObject* tgt = NULL, FXSelector sel = 0, FXuint opts = 0, int x = 0,
            int y = 0, int w = 0, int h = 0);

    // Create server-side resources
    virtual void create();

    // Scan the directories and update the items if needed, or if force is true
    void scan(FXbool force = true);

    // Return true if item is a directory
    FXbool isItemDirectory(const TreeItem* item) const;

    // Return true if item is a file
    FXbool isItemFile(const TreeItem* item) const;

    // Return true if item is executable
    FXbool isItemExecutable(const TreeItem* item) const;

    // Collapse directory tree
    virtual FXbool collapseDirTree(TreeItem* tree, FXbool notify = false);

    // Expand directory tree
    virtual FXbool expandDirTree(TreeItem* tree, FXbool notify = false);

    // Return natural sort flag
    FXbool getNaturalSort() const
    {
        return naturalsort;
    }

    // Set natural sort flag
    void setNaturalSort(const FXbool);

    // Set current file
    void setCurrentFile(const FXString& file, FXbool notify = false);

    // Return current file
    FXString getCurrentFile() const;

    // Set current directory
    void setDirectory(const FXString& pathname, FXbool notify);

    // Return current directory
    FXString getDirectory() const;

    // Return name of item
    FXString getItemFilename(const TreeItem* item) const;

    // Return absolute pathname of item
    FXString getItemPathname(const TreeItem* item) const;

    // Return the item from the absolute pathname
    TreeItem* getPathnameItem(const FXString& path);

    // Change wildcard matching pattern
    void setPattern(const FXString& ptrn);

    // Return wildcard pattern
    FXString getPattern() const
    {
        return pattern;
    }

    // Return wildcard matching mode
    FXuint getMatchMode() const
    {
        return matchmode;
    }

    // Change wildcard matching mode
    void setMatchMode(FXuint mode);

    // Return true if showing files as well as directories
    FXbool showFiles() const;

    // Show or hide normal files
    void showFiles(FXbool showing);

    // Return true if showing hidden files and directories
    FXbool shownHiddenFiles() const;

    // Show or hide hidden files and directories
    void showHiddenFiles(FXbool showing);

    // Change file associations
    void setAssociations(FileDict* assoc);

    // Return file associations
    FileDict* getAssociations() const
    {
        return associations;
    }

    // Remove items
    void removeItems(TreeItem*, TreeItem*, FXbool);

    // Display tooltip
    long onQueryTip(FXObject*, FXSelector, void*);

    // Destructor
    virtual ~DirList();
};

#endif
