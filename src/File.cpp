// File management class with progress dialog

#include "config.h"
#include "i18n.h"

#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <fcntl.h>
#include <utime.h>
#if defined(linux)
#include <sys/statfs.h>
#endif

#include <fx.h>
#include <fxkeys.h>
#include <FXPNGIcon.h>
#include <FXUTF8Codec.h>

#include "xfedefs.h"
#include "icons.h"
#include "xfeutils.h"
#include "XFileExplorer.h"
#include "OverwriteBox.h"
#include "MessageBox.h"
#include "CommandWindow.h"
#include "File.h"


// Delay before the progress bar should be shown (ms)
#define SHOW_PROGRESSBAR_DELAY      1000

// Progress dialog width
#define PROGRESSDIALOG_WIDTH        300

// Source size refresh delay  (ms)
#define SOURCESIZE_REFRESH_DELAY    500

// Copy speed compute delay  (ms)
#define COPYSPEED_DELAY    1000


// Global variables
extern FXMainWindow* mainWindow;


// One worker per active transfer. FOX widgets are accessed only by the GUI thread.
class File::Worker : public FXThread
{
public:
    explicit Worker(const std::function<int()>& operation) : task(operation) {}

    bool openChannel()
    {
        if (pipe(channel) != 0)
        {
            return false;
        }
        return fcntl(channel[0], F_SETFD, FD_CLOEXEC) != -1 &&
               fcntl(channel[1], F_SETFD, FD_CLOEXEC) != -1 &&
               fcntl(channel[0], F_SETFL, O_NONBLOCK) != -1;
    }

    void notifyGui() const
    {
        const char signal = 0;
        while (write(channel[1], &signal, 1) < 0 && errno == EINTR)
        {
        }
    }

    ~Worker() override
    {
        if (channel[0] >= 0)
        {
            ::close(channel[0]);
            ::close(channel[1]);
        }
    }

    FXint run() override
    {
        xf_native_stat = true;
        try
        {
            result = task();
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        finished.store(true);
        notifyGui();
        return 0;
    }

    const std::function<int()>& task;
    int channel[2] = {-1, -1};
    std::mutex mutex;
    std::condition_variable wake;
    std::function<void()> guiAction;
    std::exception_ptr guiFailure;
    std::exception_ptr failure;
    bool waitingForGui = false;
    bool paused = false;
    std::atomic<bool> finished{false};
    FXuint guiFinished = 0;
    int result = 0;
};


File* File::activeTransfer = NULL;


int File::runWorker(const std::function<int()>& operation)
{
    if (cancelled || transferInProgress())
    {
        return false;
    }

    // Capture GUI-owned settings before starting the thread.
    preserveDateWarning = getApp()->reg().readUnsignedEntry("OPTIONS", "preserve_date_warn", true);
    overwriteTimeFormat = getApp()->reg().readStringEntry("SETTINGS", "time_format", DEFAULT_TIME_FORMAT);

    Worker task(operation);
    if (!task.openChannel() || !getApp()->addInput(task.channel[0], INPUT_READ, this, ID_WORKER_READY))
    {
        showTransferError(_("Unable to start the file operation."));
        cancelled = true;
        return false;
    }

    worker = &task;
    if (!task.start())
    {
        worker = NULL;
        getApp()->removeInput(task.channel[0], INPUT_READ);
        showTransferError(_("Unable to start the file operation."));
        cancelled = true;
        return false;
    }

    if (pauseButton)
    {
        pauseButton->enable();
    }
    // Keep dispatching normal UI events. The caller owns the batch until this worker joins.
    activeTransfer = this;
    getApp()->runUntil(task.guiFinished);
    getApp()->removeInput(task.channel[0], INPUT_READ);
    if (!task.finished)
    {
        // A modal loop can be stopped during application shutdown.
        onCmdCancel(NULL, 0, NULL);
        while (!task.finished)
        {
            onWorkerReady(NULL, 0, NULL);
            FXThread::sleep(20000000);
        }
    }
    task.join();
    activeTransfer = NULL;
    worker = NULL;
    if (pauseButton)
    {
        pauseButton->setText(_("&Pause"));
        pauseButton->disable();
    }

    if (task.failure)
    {
        forceTimeout();
        MessageBox::error(ownerwin, BOX_OK, _("Error"), _("The file operation could not be completed."));
        cancelled = true;
        return false;
    }
    return task.result;
}


void File::onGui(const std::function<void()>& action)
{
    if (!worker || FXThread::self() != worker)
    {
        action();
        return;
    }

    std::unique_lock<std::mutex> lock(worker->mutex);
    worker->guiAction = action;
    worker->waitingForGui = true;
    worker->notifyGui();
    worker->wake.wait(lock, [this] { return !worker->waitingForGui; });
    if (worker->guiFailure)
    {
        std::rethrow_exception(worker->guiFailure);
    }
}


long File::onWorkerReady(FXObject*, FXSelector, void*)
{
    char signals[16];
    while (read(worker->channel[0], signals, sizeof(signals)) < 0 && errno == EINTR)
    {
    }
    if (worker->finished)
    {
        worker->guiFinished = 1;
        return 1;
    }

    std::function<void()> action;
    {
        std::lock_guard<std::mutex> lock(worker->mutex);
        action.swap(worker->guiAction);
    }
    if (action)
    {
        std::exception_ptr failure;
        try
        {
            action();
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        std::lock_guard<std::mutex> lock(worker->mutex);
        worker->guiFailure = failure;
        worker->waitingForGui = false;
        worker->wake.notify_one();
    }

    return 1;
}


bool File::checkpoint()
{
    std::unique_lock<std::mutex> lock(worker->mutex);
    worker->wake.wait(lock, [this] { return !worker->paused || cancelled; });
    return !cancelled;
}


void File::setTransferLabels(const FXString& source, const FXString& target, bool multiline)
{
    onGui([&] {
        if (uplabel)
        {
            uplabel->setText(multiline ? xf_multilines(source, MAX_MESSAGE_LENGTH) :
                                        xf_truncline(source, MAX_MESSAGE_LENGTH));
        }
        if (downlabel)
        {
            downlabel->setText(multiline ? xf_multilines(target, MAX_MESSAGE_LENGTH) :
                                          xf_truncline(target, MAX_MESSAGE_LENGTH));
        }
    });
}


void File::startCopyProgress(const FXString& size, FXulong bytes)
{
    onGui([&] {
        copyspeedSourcesize = bytes;
        copyspeedHsourcesize = size;
        copyProgressStarted = true;
        if ((!worker || !worker->paused) && !getApp()->hasTimeout(this, ID_COPYSPEED))
        {
            getApp()->addTimeout(this, ID_COPYSPEED, COPYSPEED_DELAY);
        }
    });
}


void File::showTransferError(const FXString& message)
{
    onGui([&] {
        if (!cancelled)
        {
            forceTimeout();
            MessageBox::error(ownerwin, BOX_OK, _("Error"), "%s", message.text());
        }
    });
}


FXuint File::askTransferError(const FXString& message)
{
    FXuint answer = BOX_CLICKED_CANCEL;
    onGui([&] {
        if (!cancelled)
        {
            forceTimeout();
            mbox->setText(message);
            answer = mbox->execute(PLACEMENT_OWNER);
            restartTimeout();
        }
    });
    return answer;
}


FXulong File::measureSource(const char* path, FXulong* progress)
{
    if (!checkpoint())
    {
        return 0;
    }
    struct stat info;
    if (xf_lstat(path, &info) != 0)
    {
        return 0;
    }

    FXulong total = info.st_size;
    if (progress)
    {
        *progress += total;
        totalsourcesize = *progress;
    }
    if (!S_ISDIR(info.st_mode))
    {
        return total;
    }

    DIR* dir = opendir(path);
    if (dir)
    {
        while (checkpoint())
        {
            struct dirent* entry = readdir(dir);
            if (!entry)
            {
                break;
            }
            if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
            {
                FXString child = FXString(path) + PATHSEPSTRING + entry->d_name;
                total += measureSource(child.text(), progress);
            }
        }
        closedir(dir);
    }
    return total;
}


// Message Map
FXDEFMAP(File) FileMap[] =
{
    FXMAPFUNC(SEL_COMMAND, File::ID_CANCEL_BUTTON, File::onCmdCancel),
    FXMAPFUNC(SEL_CLOSE, 0, File::onProgressClose),
    FXMAPFUNC(SEL_COMMAND, DialogBox::ID_CANCEL, File::onProgressClose),
    FXMAPFUNC(SEL_COMMAND, File::ID_PAUSE_BUTTON, File::onCmdPause),
    FXMAPFUNC(SEL_IO_READ, File::ID_WORKER_READY, File::onWorkerReady),
    FXMAPFUNC(SEL_TIMEOUT, File::ID_PROGRESSBAR, File::onTimeout),
    FXMAPFUNC(SEL_TIMEOUT, File::ID_SOURCESIZE, File::onSourceSizeRefresh),
    FXMAPFUNC(SEL_TIMEOUT, File::ID_COPYSPEED, File::onCopySpeed),
};


// Object implementation
FXIMPLEMENT(File, DialogBox, FileMap, ARRAYNUMBER(FileMap))


// A free-standing top-level window can be minimized independently.
class TransferProgress : public DialogBox
{
    FXDECLARE(TransferProgress)

    File* transfer = NULL;

protected:
    TransferProgress() {}

public:
    TransferProgress(FXApp* app, const FXString& title, File* file) :
        DialogBox(app, title, DECOR_TITLE | DECOR_BORDER | DECOR_STRETCHABLE | DECOR_MINIMIZE | DECOR_CLOSE),
        transfer(file)
    {
    }

    long onCancel(FXObject* sender, FXSelector sel, void* ptr)
    {
        return transfer->onCmdCancel(sender, sel, ptr);
    }
};


FXDEFMAP(TransferProgress) TransferProgressMap[] =
{
    FXMAPFUNC(SEL_CLOSE, 0, TransferProgress::onCancel),
    FXMAPFUNC(SEL_COMMAND, DialogBox::ID_CANCEL, TransferProgress::onCancel),
};

FXIMPLEMENT(TransferProgress, DialogBox, TransferProgressMap, ARRAYNUMBER(TransferProgressMap))


// Construct object
File::File(FXWindow* owner, FXString title, const FXuint operation, const FXuint num) :
DialogBox(owner, title, DECOR_TITLE | DECOR_BORDER | DECOR_STRETCHABLE)
{
    const bool separateProgress = operation == COPY || operation == MOVE || operation == DELETE;
    if (separateProgress)
    {
        progressWindow = new TransferProgress(getApp(), title, this);
    }

    // Progress window
    FXPacker* buttons = new FXPacker(progressWindow, LAYOUT_SIDE_BOTTOM | LAYOUT_FILL_X, 0, 0, 10, 10,
                                     PROGRESSDIALOG_WIDTH, PROGRESSDIALOG_WIDTH, 5, 5);
    FXVerticalFrame* contents = new FXVerticalFrame(progressWindow, LAYOUT_SIDE_TOP | FRAME_NONE | LAYOUT_FILL_X | LAYOUT_FILL_Y);

    // Pause and cancel are owned by the progress dialog's GUI thread.
    FXComposite* controls = buttons;
    if (separateProgress)
    {
        controls = new FXHorizontalFrame(buttons, LAYOUT_CENTER_X | PACK_UNIFORM_WIDTH);
        pauseButton = new FXButton(controls, _("&Pause"), NULL, this, ID_PAUSE_BUTTON, FRAME_GROOVE,
                                   0, 0, 0, 0, 20, 20);
        pauseButton->disable();
    }

    // Cancel Button
#if defined(linux)
    if (operation != MOUNT && operation != UNMOUNT)
#endif
    {
        cancelButton = new FXButton(controls, _("&Cancel"), NULL, this, File::ID_CANCEL_BUTTON, FRAME_GROOVE |
                                    LAYOUT_CENTER_X, 0, 0, 0, 0, 20, 20);
        cancelButton->setFocus();
        cancelButton->addHotKey(KEY_Escape);        
    }
    cancelled = false;

    // Progress bar
    progressbar = NULL;

    // Progress bar colors (foreground and background)
    FXuint r, g, b, l;
    FXColor textcolor, textaltcolor;
    FXColor fgcolor = getApp()->reg().readColorEntry("SETTINGS", "pbarcolor", FXRGB(10, 36, 106));
    FXColor bgcolor = getApp()->reg().readColorEntry("SETTINGS", "backcolor", FXRGB(255, 255, 255));

    // Text color is white or black depending on the background luminance
    r = FXREDVAL(bgcolor);
    g = FXGREENVAL(bgcolor);
    b = FXBLUEVAL(bgcolor);
    l = (FXuint)(0.3 * r + 0.59 * g + 0.11 * b);
    if (l < 150)
    {
        textcolor = FXRGB(255, 255, 255);
    }
    else
    {
        textcolor = FXRGB(0, 0, 0);
    }

    // Alternate text color is white or black depending on the foreground luminance
    r = FXREDVAL(fgcolor);
    g = FXGREENVAL(fgcolor);
    b = FXBLUEVAL(fgcolor);
    l = (FXuint)(0.3 * r + 0.59 * g + 0.11 * b);
    if (l < 150)
    {
        textaltcolor = FXRGB(255, 255, 255);
    }
    else
    {
        textaltcolor = FXRGB(0, 0, 0);
    }

    // Copy suffix
    copysuffix = getApp()->reg().readStringEntry("OPTIONS", "copysuffix", DEFAULT_COPY_SUFFIX);
    copysuffix_pos = getApp()->reg().readUnsignedEntry("OPTIONS", "copysuffix_pos", 0);

    // Progress dialog depends on the file operation
    switch (operation)
    {
    case COPY:
        // Labels and progress bar
        uplabel = new FXLabel(contents, _("Source:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        downlabel = new FXLabel(contents, _("Target:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        progressbar = new FXProgressBar(contents, NULL, 0, LAYOUT_FILL_X | TEXTFIELD_NORMAL | PROGRESSBAR_PERCENTAGE,
                                        0, 0, 0, 0, 0, 0, 0, 0); // 0 top and bottom pads
        progressbar->setBarColor(fgcolor);
        progressbar->setTextColor(textcolor);
        progressbar->setTextAltColor(textaltcolor);
        datatext = _("Copied data:");
        datalabel = new FXLabel(contents, datatext, NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        timetext = _("Remaining time:");
        timelabel = new FXLabel(contents, timetext, NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);

        // Timer on
        getApp()->addTimeout(this, File::ID_PROGRESSBAR, SHOW_PROGRESSBAR_DELAY);
        break;

    case MOVE:
        // Labels and progress bar
        uplabel = new FXLabel(contents, _("Source:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        downlabel = new FXLabel(contents, _("Target:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        progressbar = new FXProgressBar(contents, NULL, 0, LAYOUT_FILL_X | TEXTFIELD_NORMAL | PROGRESSBAR_PERCENTAGE,
                                        0, 0, 0, 0, 0, 0, 0, 0); // 0 top and bottom pads
        progressbar->setBarColor(fgcolor);
        progressbar->setTextColor(textcolor);
        progressbar->setTextAltColor(textaltcolor);
        datatext = _("Moved data:");
        datalabel = new FXLabel(contents, datatext, NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        timetext = _("Remaining time:");
        timelabel = new FXLabel(contents, timetext, NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);

        // Timer on
        getApp()->addTimeout(this, File::ID_PROGRESSBAR, SHOW_PROGRESSBAR_DELAY);
        break;

    case DELETE:
        // Labels
        uplabel = new FXLabel(contents, _("Delete:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        downlabel = new FXLabel(contents, _("From:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        datalabel = NULL;
        timelabel = NULL;

        // Timer on
        getApp()->addTimeout(this, File::ID_PROGRESSBAR, SHOW_PROGRESSBAR_DELAY);
        break;

    case CHMOD:
        // Labels
        uplabel = new FXLabel(contents, _("Changing permissions..."), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        downlabel = new FXLabel(contents, _("File: "), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        datalabel = NULL;
        timelabel = NULL;
        break;

    case CHOWN:
        // Labels
        uplabel = new FXLabel(contents, _("Changing owner..."), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        downlabel = new FXLabel(contents, _("File: "), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        datalabel = NULL;
        timelabel = NULL;

        // Timer on
        getApp()->addTimeout(this, File::ID_PROGRESSBAR, SHOW_PROGRESSBAR_DELAY);
        break;

#if defined(linux)
    case MOUNT:
        // Labels
        uplabel = new FXLabel(contents, _("Mount file system..."), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        downlabel = new FXLabel(contents, _("Mounting folder:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        datalabel = NULL;
        timelabel = NULL;

        // Timer on
        getApp()->addTimeout(this, File::ID_PROGRESSBAR, SHOW_PROGRESSBAR_DELAY);
        break;

    case UNMOUNT:
        // Labels
        uplabel = new FXLabel(contents, _("Unmount file system..."), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        downlabel = new FXLabel(contents, _("Unmounting folder:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_X);
        datalabel = NULL;
        timelabel = NULL;

        // Timer on
        getApp()->addTimeout(this, File::ID_PROGRESSBAR, SHOW_PROGRESSBAR_DELAY);
        break;
#endif

    default: // Other : RENAME, SYMLINK, ARCHIVE, EXTRACT, PKG_INSTALL, PKG_UNINSTALL
        // Progress dialog not used
        uplabel = NULL;
        downlabel = NULL;
        datalabel = NULL;
        timelabel = NULL;
    }

    FXbool confirm_overwrite = getApp()->reg().readUnsignedEntry("OPTIONS", "confirm_overwrite", true);

    // Initialize the overwrite flags
    if (confirm_overwrite)
    {
        overwrite = false;
        overwrite_all = false;
        skip_all = false;
    }
    else
    {
        overwrite = true;
        overwrite_all = true;
        skip_all = false;
    }

    // Total read data
    totaldataread = 0;
    prevTotaldataread = 0;
    
    // Vector of copy speeds
    for (FXuint i = 0; i < NMAX_COPY_SPEED; i++)
    {
        vecCopyspeed[i] = 0.0;
    }
    numcopyspeed = 0;
    
    // Owner window
    ownerwin = owner;

    // Operation
    op = operation;

    // Number of selected items
    numsel = num;

    // Error message box
    mbox = new MessageBox(ownerwin, _("Error"), "", bigerroricon, BOX_OK_CANCEL | DECOR_TITLE | DECOR_BORDER);

    // Total data size
    totalsourcesize = 0;

}


// Destructor
File::~File()
{
    if (op == COPY || op == MOVE)
    {
        getApp()->removeTimeout(this, File::ID_SOURCESIZE);
    }
    getApp()->removeTimeout(this, File::ID_PROGRESSBAR);
    getApp()->removeTimeout(this, File::ID_COPYSPEED);

    delete progressbar;
    delete mbox;
    if (progressWindow != this)
    {
        delete progressWindow;
    }
}


// Create and initialize
void File::create()
{
    DialogBox::create();
    if (progressWindow != this)
    {
        progressWindow->create();
    }
}


// Force timeout for progress dialog (used before opening confirmation or error dialogs)
void File::forceTimeout(void)
{
    getApp()->removeTimeout(this, File::ID_PROGRESSBAR);
    if (progressWindow == this || !progressWindow->isMinimized())
    {
        progressWindow->hide();
    }
    getApp()->forceRefresh();
    getApp()->flush();
}


// Restart timeout for progress dialog  (used after closing confirmation or error dialogs)
void File::restartTimeout(void)
{
    if (progressWindow == this || (!progressWindow->shown() && !progressWindow->isMinimized()))
    {
        getApp()->addTimeout(this, File::ID_PROGRESSBAR, SHOW_PROGRESSBAR_DELAY);
    }
}


// Read bytes
FXlong File::fullread(int fd, FXuchar* ptr, FXlong len)
{
    FXlong nread;

#ifdef EINTR
    do
    {
        nread = read(fd, ptr, len);
    }
    while (nread < 0 && errno == EINTR);
#else
    nread = read(fd, ptr, len);
#endif
    return nread;
}


// Write bytes
FXlong File::fullwrite(int fd, const FXuchar* ptr, FXlong len)
{
    FXlong nwritten, ntotalwritten = 0;

    while (len > 0)
    {
        nwritten = write(fd, ptr, len);
        if (nwritten < 0)
        {
#ifdef EINTR
            if (errno == EINTR)
            {
                continue;
            }
#endif
            return -1;
        }
        ntotalwritten += nwritten;
        ptr += nwritten;
        len -= nwritten;
    }
    return ntotalwritten;
}


// Construct overwrite dialog and get user answer
FXuint File::getOverwriteAnswer(FXString srcpath, FXString tgtpath, FXbool restart_timeout)
{
    // Message string
    FXString msg;

    if (xf_isdirectory(tgtpath))
    {
        msg.format(_("Folder %s already exists.\nOverwrite?\n=> Caution, files within this folder could be overwritten!"),
                   tgtpath.text());
    }
    else
    {
        msg.format(_("File %s already exists.\nOverwrite?"), tgtpath.text());
    }

    // Read time format
    const bool threaded = worker && FXThread::self() == worker;
    FXString timeformat = threaded ? overwriteTimeFormat :
                          getApp()->reg().readStringEntry("SETTINGS", "time_format", DEFAULT_TIME_FORMAT);

    // Get the size and mtime of the source and target
    struct stat linfo;
    FXString srcsize, srcmtime, tgtsize, tgtmtime;
    FXbool statsrc = false, stattgt = false;
    if (xf_lstat(srcpath.text(), &linfo) == 0)
    {
        statsrc = true;
        onGui([&] { srcmtime = FXSystem::time(timeformat.text(), linfo.st_mtime); });
        char buf[MAXPATHLEN];
        if (S_ISDIR(linfo.st_mode)) // Folder
        {
            FXulong dirsize = 0;
            FXuint nbfiles = 0, nbsubfolders = 0;
            FXulong totalsize = 0;
            FXbool readsuccess = true;
            dirsize = threaded ? measureSource(srcpath.text()) :
                      xf_pathsize(srcpath.text(), &nbfiles, &nbsubfolders, &totalsize, &readsuccess);

#if __WORDSIZE == 64
            snprintf(buf, sizeof(buf), "%lu", dirsize);
#else
            snprintf(buf, sizeof(buf), "%llu", dirsize);
#endif
        }
        else // File
        {
#if __WORDSIZE == 64
            snprintf(buf, sizeof(buf), "%lu", (FXulong)linfo.st_size);
#else
            snprintf(buf, sizeof(buf), "%llu", (FXulong)linfo.st_size);
#endif
        }
        srcsize = xf_humansize(buf);
    }
    if (xf_lstat(tgtpath.text(), &linfo) == 0)
    {
        stattgt = true;
        onGui([&] { tgtmtime = FXSystem::time(timeformat.text(), linfo.st_mtime); });
        char buf[64];
        if (S_ISDIR(linfo.st_mode)) // Folder
        {
            FXulong dirsize = 0;
            FXuint nbfiles = 0, nbsubfolders = 0;
            FXulong totalsize = 0;
            FXbool readsuccess = true;
            dirsize = threaded ? measureSource(tgtpath.text()) :
                      xf_pathsize(tgtpath.text(), &nbfiles, &nbsubfolders, &totalsize, &readsuccess);

#if __WORDSIZE == 64
            snprintf(buf, sizeof(buf), "%lu", dirsize);
#else
            snprintf(buf, sizeof(buf), "%llu", dirsize);
#endif
        }
        else // File
        {
#if __WORDSIZE == 64
            snprintf(buf, sizeof(buf), "%lu", (FXulong)linfo.st_size);
#else
            snprintf(buf, sizeof(buf), "%llu", (FXulong)linfo.st_size);
#endif
        }
        tgtsize = xf_humansize(buf);
    }

    FXuint answer = 0;
    onGui([&] {
        if (cancelled)
        {
            return;
        }
        if (threaded)
        {
            forceTimeout();
        }
        // Overwrite dialog
        OverwriteBox* dlg;
        if (statsrc && stattgt)
        {
            if (numsel == 1)
            {
                dlg = new OverwriteBox(ownerwin, _("Confirm Overwrite"), msg, srcsize, srcmtime, tgtsize, tgtmtime,
                                       OVWBOX_SINGLE_FILE);
            }
            else
            {
                dlg = new OverwriteBox(ownerwin, _("Confirm Overwrite"), msg, srcsize, srcmtime, tgtsize, tgtmtime);
            }
        }
        else
        {
            if (numsel == 1)
            {
                dlg = new OverwriteBox(ownerwin, _("Confirm Overwrite"), msg, OVWBOX_SINGLE_FILE);
            }
            else
            {
                dlg = new OverwriteBox(ownerwin, _("Confirm Overwrite"), msg);
            }
        }

        answer = dlg->execute(PLACEMENT_OWNER);
        delete dlg;

        if (restart_timeout)
        {
            restartTimeout();
        }

    });

    return answer;
}


File::Destination File::identifyDestination(const FXString& path, const struct stat& info, bool followLinks)
{
    Destination destination;
    destination.path = path;
    destination.device = info.st_dev;
    destination.inode = info.st_ino;
    destination.followLinks = followLinks;
    return destination;
}


bool File::destinationFailed(const FXString& path, int error)
{
    const bool removed = error == ENOENT || error == ENOTDIR;
    if (copyingForMove || op != COPY)
    {
        if (removed)
            destinationError.format(_("Move stopped because the destination was removed or replaced: %s"), path.text());
        else
            destinationError.format(_("Move stopped because the destination could not be checked: %s (%s)"),
                                    path.text(), strerror(error));
    }
    else
    {
        if (removed)
            destinationError.format(_("Copy stopped because the destination was removed or replaced: %s"), path.text());
        else
            destinationError.format(_("Copy stopped because the destination could not be checked: %s (%s)"),
                                    path.text(), strerror(error));
    }

    cancelled = true;
    return false;
}


bool File::checkDestination(const Destination& destination)
{
    if (destination.path.empty())
    {
        return true;
    }

    struct stat info;
    int result = destination.followLinks ? ::stat(destination.path.text(), &info) :
                                          ::lstat(destination.path.text(), &info);
    if (result != 0)
    {
        return destinationFailed(destination.path, errno);
    }
    if (info.st_dev != destination.device || info.st_ino != destination.inode)
    {
        return destinationFailed(destination.path, ENOENT);
    }
    return true;
}


bool File::checkBatchDestination(const FXString& target)
{
    if (batchDestination.path.empty())
    {
        return true;
    }

    const FXString path = FXPath::absolute(target);
    if (path == batchDestination.path || FXPath::directory(path) == batchDestination.path)
    {
        return checkDestination(batchDestination);
    }
    return true;
}


bool File::captureDestinationDirectory(const FXString& path, Destination& destination)
{
    struct stat info;
    if (::stat(path.text(), &info) != 0)
    {
        return destinationFailed(path, errno);
    }
    if (!S_ISDIR(info.st_mode))
    {
        return destinationFailed(path, ENOTDIR);
    }
    destination = identifyDestination(path, info, true);
    return true;
}


bool File::checkMovedEntry(const FXString& source)
{
    if (!deletingMovedSource)
    {
        return true;
    }

    const auto entry = movedEntries.find(source);
    return entry != movedEntries.end() && checkDestination(entry->second);
}


void File::warnTransferInProgress(FXWindow* owner)
{
    MessageBox box(owner->getShell(), _("File Operation in Progress"),
                   _("A file operation is already running. Wait for it to finish, or cancel it before starting another."),
                   bigwarningicon, BOX_OK | DECOR_TITLE | DECOR_BORDER);
    box.execute(PLACEMENT_OWNER);
}


void File::warnTransferCancelled(const FXString& message)
{
    forceTimeout();
    const FXString& warning = destinationError.empty() ? message : destinationError;
    FXWindow* owner = mainWindow ? mainWindow : ownerwin->getShell();
    MessageBox box(owner, _("Warning"), warning, bigwarningicon, BOX_OK | DECOR_TITLE | DECOR_BORDER);
    box.execute(PLACEMENT_OWNER);
}


// Copy ordinary file
// Return  0 to allow displaying an error message in the calling function
// Return -1 to prevent displaying an error message in the calling function
// Return -2 when an error has occurred during the copy
int File::copyfile(const FXString& source, const FXString& target, const FXString& hsourcesize,
                   const FXulong sourcesize, const FXulong tstart, const FXbool preserve_date,
                   const Destination& parent)
{
    FXString destfile;
    FXuchar buffer[BUFFER_COPY_SIZE];
    struct stat info;
    struct utimbuf timbuf;
    FXlong nread, nwritten;
    int src, dst;
    int ok = false;
    Destination output;

    FXbool warn = preserveDateWarning;

    setTransferLabels(_("Source: ") + source, _("Target: ") + target);
    startCopyProgress(hsourcesize, sourcesize);

    if ((src = ::open(source.text(), O_RDONLY)) >= 0)
    {
        if (xf_stat(source.text(), &info) == 0)
        {
            // If destination is a directory
            if (xf_isdirectory(target))
            {
                destfile = target + PATHSEPSTRING + FXPath::name(source);
            }
            else
            {
                destfile = target;
            }

            // File is on an MTP mount
            if (destfile.contains("mtp:host="))
            {
                // Update read data size
                if (xf_lstat(source.text(), &info) == 0)
                {
                    totaldataread += (FXulong)info.st_size;
                }

                // If cancel button was clicked, close files and return
                if (!checkpoint())
                {
                    ::close(src);

                    return false;
                }

                if (!checkDestination(parent))
                {
                    ::close(src);
                    return false;
                }

                // Copy using gio command (regular copy does not work on MTP mounts)
                FXString cmd = "gio copy " + xf_quote(source) + " " + xf_quote(destfile);
                FXString ret = xf_getcommandoutput(cmd);
                if (!checkDestination(parent))
                {
                    ::close(src);
                    return false;
                }

                // An error has occurred
                if (ret != "")
                {
                    FXString str;
                    str.format(_("Can't copy file %s: %s"), target.text(), ret.text());
                    FXuint answer = askTransferError(str);
                    if (answer == BOX_CLICKED_CANCEL)
                    {
                        cancelled = true;
                        ::close(src);
                        
                        return false;
                    }
                    else
                    {
                        ok = -2; // An error has occurred
                    }
                }
                else
                {
                    ok = true;
                }
            }
    
            // File is on a regular file system
            else
            {
                if (!checkpoint() || !checkDestination(parent))
                {
                    ::close(src);
                    return false;
                }

                // Copy file block by block
                if ((dst = ::open(destfile.text(), O_WRONLY | O_CREAT | O_TRUNC, info.st_mode)) >= 0)
                {
                    struct stat outputInfo;
                    if (fstat(dst, &outputInfo) != 0)
                    {
                        destinationFailed(destfile, errno);
                        ::close(dst);
                        ::close(src);
                        return false;
                    }
                    output = identifyDestination(destfile, outputInfo, true);
                    using Clock = std::chrono::steady_clock;
                    auto nextCheck = Clock::now();

                    int error = false;

                    while (1)
                    {
                        if (!checkpoint())
                        {
                            ::close(dst);
                            ::close(src);
                            return false;
                        }
                        errno = 0;
                        nread = File::fullread(src, buffer, sizeof(buffer));

                        int errcode = errno;
                        if (nread < 0)
                        {
                            FXString str;
                            if (errcode)
                            {
                                str.format(_("Can't copy file %s: %s"), target.text(), strerror(errcode));
                            }
                            else
                            {
                                str.format(_("Can't copy file %s"), target.text());
                            }
                            FXuint answer = askTransferError(str);
                            if (answer == BOX_CLICKED_CANCEL)
                            {
                                ::close(dst);
                                ::close(src);
                                cancelled = true;

                                return false;
                            }
                            else
                            {
                                error = true; // An error has occurred
                                break;
                            }
                        }
                        if (nread == 0)
                        {
                            break;
                        }

                        // If cancel button was clicked, close files and return
                        if (!checkpoint())
                        {
                            ::close(dst);
                            ::close(src);

                            return false;
                        }
                        const auto now = Clock::now();
                        if (now >= nextCheck)
                        {
                            if (!checkDestination(parent) || !checkDestination(output))
                            {
                                ::close(dst);
                                ::close(src);
                                return false;
                            }
                            nextCheck = now + std::chrono::milliseconds(250);
                        }
                        errno = 0;
                        nwritten = File::fullwrite(dst, buffer, nread);
                        errcode = errno;
                        if (nwritten >= 0)
                        {
                            totaldataread += nwritten;
                        }
                        if (nwritten < 0)
                        {
                            if (!checkDestination(parent) || !checkDestination(output))
                            {
                                ::close(dst);
                                ::close(src);
                                return false;
                            }
                            FXString str;
                            if (errcode)
                            {
                                str.format(_("Can't copy file %s: %s"), target.text(), strerror(errcode));
                            }
                            else
                            {
                                str.format(_("Can't copy file %s"), target.text());
                            }
                            FXuint answer = askTransferError(str);
                            if (answer == BOX_CLICKED_CANCEL)
                            {
                                ::close(dst);
                                ::close(src);
                                cancelled = true;
                                
                                return false;
                            }
                            else
                            {
                                error = true; // An error has occurred
                            }
                        }

                    }

                    // An error has occurred
                    if (error)
                    {
                        ok = -2;
                    }
                    else
                    {
                        ok = true;
                    }

                    if (!checkDestination(parent) || !checkDestination(output))
                    {
                        ::close(dst);
                        ::close(src);
                        return false;
                    }
                    ::close(dst);

                    // Keep original date if asked
                    if (preserve_date)
                    {
                        timbuf.actime = info.st_atime;
                        timbuf.modtime = info.st_mtime;
                        errno = 0;
                        int rc = utime(destfile.text(), &timbuf);
                        int errcode = errno;
                        if (warn && rc)
                        {
                            FXString str;
                            if (errcode)
                            {
                                str.format(_("Can't preserve date when copying file %s : %s"), target.text(),
                                           strerror(errcode));
                            }
                            else
                            {
                                str.format(_("Can't preserve date when copying file %s"), target.text());
                            }
                            FXuint answer = askTransferError(str);
                            if (answer == BOX_CLICKED_CANCEL)
                            {
                                ::close(src);
                                cancelled = true;
                                
                                return false;
                            }
                        }
                    }
                }

#if defined(linux)
                // If source file is on a ISO9660 file system (CD or DVD, thus read-only)
                // then add to the target the write permission for the user
                if (ok)
                {
                    struct statfs fs;
                    if ((statfs(source.text(), &fs) == 0) && (fs.f_type == 0x9660))
                    {
                        ::chmod(target.text(), info.st_mode | S_IWUSR);
                    }
                }
#endif
            }
        }
        ::close(src);
    }
    // File cannot be opened
    else
    {
        int errcode = errno;

        FXString str;
        if (errcode)
        {
            str.format(_("Can't copy file %s: %s"), target.text(), strerror(errcode));
        }
        else
        {
            str.format(_("Can't copy file %s"), target.text());
        }
        FXuint answer = askTransferError(str);
        if (answer == BOX_CLICKED_CANCEL)
        {
            cancelled = true;

            return false;
        }
        ok = -1;        // Prevent displaying an error message
                        // in the calling function
    }

    if (!checkDestination(parent))
    {
        return false;
    }
    if (ok == true)
    {
        if (output.path.empty())
        {
            struct stat outputInfo;
            if (::stat(destfile.text(), &outputInfo) != 0)
            {
                return destinationFailed(destfile, errno);
            }
            output = identifyDestination(destfile, outputInfo, true);
        }
        if (!checkDestination(output))
        {
            return false;
        }
        if (copyingForMove)
        {
            movedEntries[source] = output;
        }
    }
    return ok;
}


// Copy directory
int File::copydir(const FXString& source, const FXString& target, const FXString& hsourcesize, const FXulong sourcesize,
                  const FXulong tstart, struct stat& parentinfo, inodelist* inodes, const FXbool preserve_date)
{
    DIR* dirp;
    struct dirent* dp;
    struct stat linfo;
    struct utimbuf timbuf;
    inodelist* in, inode;
    FXString destfile, oldchild, newchild;

    FXbool warn = preserveDateWarning;

    setTransferLabels(_("Source: ") + source, _("Target: ") + target);
    // Destination file
    destfile = target;

    // See if visited this inode already
    for (in = inodes; in; in = in->next)
    {
        if (in->st_ino == parentinfo.st_ino)
        {
            return copyingForMove ? false : true;
        }
    }

    // Try make directory, if none exists yet
    if ((::mkdir(destfile.text(), parentinfo.st_mode | S_IWUSR) != 0) && (errno != EEXIST))
    {
        return false;
    }

    if (::lstat(destfile.text(), &linfo) != 0)
    {
        return destinationFailed(destfile, errno);
    }
    if (!S_ISDIR(linfo.st_mode))
    {
        return false;
    }

    const Destination output = identifyDestination(destfile, linfo);

    // Try open directory to copy
    dirp = opendir(source.text());
    if (!dirp)
    {
        return false;
    }

    // Add this to the list
    inode.st_ino = linfo.st_ino;
    inode.next = inodes;
    FXbool copyerror = false;

    // Copy stuff
    while ((dp = readdir(dirp)) != NULL)
    {
        if ((dp->d_name[0] != '.') || ((dp->d_name[1] != '\0') && ((dp->d_name[1] != '.') || (dp->d_name[2] != '\0'))))
        {
            oldchild = source;
            if (!ISPATHSEP(oldchild[oldchild.length() - 1]))
            {
                oldchild.append(PATHSEP);
            }
            oldchild.append(dp->d_name);
            newchild = destfile;
            if (!ISPATHSEP(newchild[newchild.length() - 1]))
            {
                newchild.append(PATHSEP);
            }
            newchild.append(dp->d_name);
            int result = copyrec(oldchild, newchild, hsourcesize, sourcesize, tstart, &inode, preserve_date, output);
            if (result != true)
            {
                copyerror = true;
                // If the cancel button was pressed
                if (!checkpoint())
                {
                    closedir(dirp);
                    return false;
                }
                // Report errors that have not already been displayed by copyrec().
                else if (result == 0)
                {
                    FXString str;
                    if (xf_isdirectory(oldchild))
                    {
                        str.format(_("Can't copy folder %s : Permission denied"), oldchild.text());
                    }
                    else
                    {
                        str.format(_("Can't copy file %s : Permission denied"), oldchild.text());
                    }
                    FXuint answer = askTransferError(str);
                    if (answer == BOX_CLICKED_CANCEL)
                    {
                        closedir(dirp);
                        cancelled = true;
                        return false;
                    }
                }
            }
        }
    }

    // Close directory
    closedir(dirp);

    if (!checkpoint() || !checkDestination(output))
    {
        return false;
    }

    // Keep original date if asked
    if (preserve_date && !target.contains("mtp:host="))  // Don't report error if MTP mount
    {
        if (xf_lstat(source.text(), &linfo) == 0)
        {
            timbuf.actime = linfo.st_atime;
            timbuf.modtime = linfo.st_mtime;
            errno = 0;
            int rc = utime(destfile.text(), &timbuf);
            int errcode = errno;
            if (warn && rc)
            {
                FXString str;
                if (errcode)
                {
                    str.format(_("Can't preserve date when copying folder %s: %s"), target.text(), strerror(errcode));
                }
                else
                {
                    str.format(_("Can't preserve date when copying folder %s"), target.text());
                }
                FXuint answer = askTransferError(str);
                if (answer == BOX_CLICKED_CANCEL)
                {
                    cancelled = true;
                    return false;
                }
            }
        }
    }

    if (!checkDestination(output))
    {
        return false;
    }
    if (!copyerror && copyingForMove)
    {
        movedEntries[source] = output;
    }

    // Preserve partial-copy failures so a move never deletes an incomplete source.
    return copyerror ? -2 : true;
}


// Recursive copy
int File::copyrec(const FXString& source, const FXString& target, const FXString& hsourcesize, const FXulong sourcesize,
                  const FXulong tstart, inodelist* inodes, const FXbool preserve_date, const Destination& parent)
{
    if (!checkpoint() || !checkDestination(parent))
    {
        return false;
    }

    struct stat linfo1, linfo2;

    // Source file or directory does not exist
    if (xf_lstat(source.text(), &linfo1) != 0)
    {
        return false;
    }

    // If target is not a directory, remove it if allowed
    if (xf_lstat(target.text(), &linfo2) == 0)
    {
        if (!S_ISDIR(linfo2.st_mode))
        {
            if (!(overwrite | overwrite_all))
            {
                return false;
            }
            if (unlink(target.text()) != 0)
            {
                return false;
            }
        }
    }

    // Source is directory: copy recursively
    if (S_ISDIR(linfo1.st_mode))
    {
        int result = File::copydir(source, target, hsourcesize, sourcesize, tstart, linfo1, inodes, preserve_date);
        return !cancelled && checkDestination(parent) ? result : false;
    }

    // Source is regular file: copy block by block
    if (S_ISREG(linfo1.st_mode))
    {
        return File::copyfile(source, target, hsourcesize, sourcesize, tstart, preserve_date, parent);
    }

    // Remove target if it already exists
    if (xf_existfile(target))
    {
        int ret = removeItem(target);
        if (ret != true)
        {
            return false;
        }
    }

    int result;
    if (S_ISFIFO(linfo1.st_mode))
    {
        result = mkfifo(target.text(), linfo1.st_mode);
    }
    else if (S_ISBLK(linfo1.st_mode) || S_ISCHR(linfo1.st_mode) || S_ISSOCK(linfo1.st_mode))
    {
        result = mknod(target.text(), linfo1.st_mode, linfo1.st_rdev);
    }
    else if (S_ISLNK(linfo1.st_mode))
    {
        FXString lnkfile = xf_readlink(source);
        result = ::symlink(lnkfile.text(), target.text());
    }
    else
    {
        return false;
    }

    if (!checkDestination(parent) || result != 0)
    {
        return false;
    }
    if (::lstat(target.text(), &linfo2) != 0)
    {
        return destinationFailed(target, errno);
    }
    if (copyingForMove)
    {
        movedEntries[source] = identifyDestination(target, linfo2);
    }
    return true;
}


// Copy file (with progress dialog)
// Return  0 to allow displaying an error message in the calling function
// Return -1 to prevent displaying an error message in the calling function
int File::copy(const FXString& source, const FXString& target, const FXString& hsourcesize, const FXulong sourcesize,
               const FXulong tstart, const FXbool confirm_dialog, const FXbool preserve_date)
{
    return runWorker([&] { return copyItem(source, target, hsourcesize, sourcesize, tstart, confirm_dialog, preserve_date); });
}


int File::copyItem(const FXString& source, const FXString& target, const FXString& hsourcesize, const FXulong sourcesize,
               const FXulong tstart, const FXbool confirm_dialog, const FXbool preserve_date)
{
    FXString targetfile;

    if (!checkpoint() || !checkBatchDestination(target))
    {
        return false;
    }

    // Source doesn't exist
    if (!xf_existfile(source))
    {
        FXString message;
        message.format(_("Source %s doesn't exist"), source.text());
        showTransferError(message);
        return -1;
    }

    // Source and target are identical
    if (xf_isidentical(target, source))
    {
        FXString message;
        message.format(_("Destination %s is identical to source"), target.text());
        showTransferError(message);
        return -1;
    }

    // Source path is included into target path
    FXString str = source + PATHSEPSTRING;
    if (target.left(str.length()) == str)
    {
        FXString message;
        message.format(_("Target %s is a sub-folder of source"), target.text());
        showTransferError(message);
        return -1;
    }

    // Target is an existing directory
    if (xf_isdirectory(target))
    {
        targetfile = target + PATHSEPSTRING + FXPath::name(source);
    }
    else
    {
        targetfile = target;
    }

    // Source and target are identical => add a suffix to the name
    if (xf_isidentical(source, targetfile))
    {
        FXString pathname = xf_cleanpath(targetfile);
        targetfile = xf_buildcopyname(pathname, xf_isdirectory(pathname), copysuffix, copysuffix_pos); // Remove trailing / if any
    }
    const FXString parentPath = FXPath::directory(FXPath::absolute(targetfile));
    Destination parent;
    if (!captureDestinationDirectory(parentPath, parent))
    {
        return false;
    }

    // Source and target file are identical
    if (xf_isidentical(targetfile, source))
    {
        FXString message;
        message.format(_("Destination %s is identical to source"), targetfile.text());
        showTransferError(message);
        return -1;
    }

    return copyTo(source, targetfile, hsourcesize, sourcesize, tstart, confirm_dialog, preserve_date, parent);
}


int File::copyTo(const FXString& source, const FXString& targetfile, const FXString& hsourcesize, FXulong sourcesize,
                 FXulong tstart, FXbool confirm_dialog, FXbool preserve_date, const Destination& parent)
{
    if (!checkDestination(parent))
    {
        return false;
    }

    // Target already exists
    if (xf_existfile(targetfile))
    {
        // Overwrite dialog if necessary
        if ((!(overwrite_all | skip_all)) & confirm_dialog)
        {
            setTransferLabels(_("Source: ") + source, _("Target: ") + targetfile, true);
            FXuint answer = getOverwriteAnswer(source, targetfile);
            switch (answer)
            {
            // Cancel
            case 0:
                onGui([&] { forceTimeout(); });
                cancelled = true;
                return false;

                break;

            // Overwrite
            case 1:
                overwrite = true;
                break;

            // Overwrite all
            case 2:
                overwrite_all = true;
                break;

            // Skip
            case 3:
                overwrite = false;
                break;

            // Skip all
            case 4:
                skip_all = true;
                break;
            }
        }
        if ((!(overwrite | overwrite_all)) | skip_all)
        {
            return true;
        }

        if (!checkDestination(parent))
        {
            return false;
        }

        // Remove targetfile if source is not a directory
        if (!xf_isdirectory(source))
        {
            if (removeItem(targetfile) != true)
            {
                onGui([&] { forceTimeout(); });
                return false;
            }
        }
    }

    // Copy file or directory
    int result = File::copyrec(source, targetfile, hsourcesize, sourcesize, tstart, NULL, preserve_date, parent);
    return !cancelled && checkDestination(parent) ? result : false;
}


// Remove file or directory (with progress dialog)
// Return  0 to allow displaying an error message in the calling function
// Return -1 to prevent displaying an error message in the calling function
int File::remove(const FXString& file)
{
    return runWorker([&] { return removeItem(file); });
}


int File::removeItem(const FXString& file, bool insideDirectory)
{
    struct stat linfo;
    if (!checkpoint())
    {
        return false;
    }

    if (xf_lstat(file.text(), &linfo) == 0)
    {
        // It is a directory
        if (S_ISDIR(linfo.st_mode))
        {
            DIR* dirp = opendir(file.text());
            if (dirp)
            {
                struct dirent* dp;
                FXString child;

                // Set labels for progress dialog
                setTransferLabels(_("Delete folder: ") + file, _("From: ") + FXPath::directory(FXPath::absolute(file)));

                // If cancel button was clicked, return
                if (!checkpoint())
                {
                    closedir(dirp);
                    return false;
                }

                while ((dp = readdir(dirp)) != NULL)
                {
                    if ((dp->d_name[0] != '.') ||
                        ((dp->d_name[1] != '\0') && ((dp->d_name[1] != '.') || (dp->d_name[2] != '\0'))))
                    {
                        child = file;
                        if (!ISPATHSEP(child[child.length() - 1]))
                        {
                            child.append(PATHSEP);
                        }
                        child.append(dp->d_name);
                        int result = removeItem(child, true);
                        if (!result || (deletingMovedSource && result != true))
                        {
                            closedir(dirp);
                            return false;
                        }
                    }
                }
                closedir(dirp);
            }
            if (!checkpoint() || !checkMovedEntry(file))
            {
                return false;
            }
            if (rmdir(file.text()) == -1)
            {
                int errcode = errno;
                FXString str;
                if (errcode)
                {
                    str.format(_("Can't delete folder %s: %s"), file.text(), strerror(errcode));
                }
                else
                {
                    str.format(_("Can't delete folder %s"), file.text());
                }
                FXuint answer = askTransferError(str);
                if (answer == BOX_CLICKED_CANCEL)
                {
                    cancelled = true;
                    return false;
                }
                return -1; // To prevent displaying an error message
                // in the calling function
            }
            else
            {
                return true;
            }
        }
        else
        {
            // If it was not a directory
            if (!insideDirectory)
            {
                // Set labels for progress dialog
                setTransferLabels(_("Delete:") + file, _("From: ") + FXPath::directory(FXPath::absolute(file)));

                // If cancel button was clicked, return
                if (!checkpoint())
                {
                    return false;
                }
            }
            if (!checkpoint() || !checkMovedEntry(file))
            {
                return false;
            }
            if (unlink(file.text()) == -1)
            {
                int errcode = errno;
                FXString str;
                if (errcode)
                {
                    str.format(_("Can't delete file %s: %s"), file.text(), strerror(errcode));
                }
                else
                {
                    str.format(_("Can't delete file %s"), file.text());
                }
                FXuint answer = askTransferError(str);
                if (answer == BOX_CLICKED_CANCEL)
                {
                    cancelled = true;
                    return false;
                }
                return -1;      // To prevent displaying an error message
                                // in the calling function
            }
            else
            {
                return true;
            }
        }
    }
    return -1;
}


// Rename a file or a directory (no progress dialog)
// Return  0 to allow displaying an error message in the calling function
// Return -1 to prevent displaying an error message in the calling function
int File::rename(const FXString& source, const FXString& target)
{
    // Source doesn't exist
    if (!xf_existfile(source))
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("Source %s doesn't exist"), source.text());
        return -1;
    }

    // Source and target are identical
    if (xf_isidentical(target, source))
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("Destination %s is identical to source"), target.text());
        return -1;
    }

    // Target already exists => only allow overwriting destination if both source and target are files
    if (xf_existfile(target))
    {
        // Source or target are a directory
        if (xf_isdirectory(source) || xf_isdirectory(target))
        {
            MessageBox::error(this, BOX_OK, _("Error"), _("Destination %s already exists"), target.text());
            return -1;
        }
        // Source and target are files
        else
        {
            // Overwrite dialog if necessary
            if (!(overwrite_all | skip_all))
            {
                FXuint answer = getOverwriteAnswer(source, target, false); // Don't restart timeout
                switch (answer)
                {
                // Cancel
                case 0:
                    cancelled = true;
                    return false;

                    break;

                // Overwrite
                case 1:
                    overwrite = true;
                    break;

                // Overwrite all
                case 2:
                    overwrite_all = true;
                    break;

                // Skip
                case 3:
                    overwrite = false;
                    break;

                // Skip all
                case 4:
                    skip_all = true;
                    break;
                }
            }

            if ((!(overwrite | overwrite_all)) | skip_all)
            {
                return true;
            }
        }
    }

    // File is on an MTP mount
    if (source.contains("mtp:host="))
    {       
        // Rename using gio command (regular rename does not work on MTP mounts)
        FXString cmd = "cd " + xf_quote(FXPath::directory(source)) +  "; gio rename " 
                       + xf_quote(FXPath::name(source)) + " " + xf_quote(FXPath::name(target));       
        FXString ret = xf_getcommandoutput(cmd);

        // An error has occurred
        if (ret != "")
        {
            forceTimeout();
            MessageBox::error(this, BOX_OK, _("Error"), _("Can't rename to target %s: %s"), target.text(),
                              ret.text());

            return -1;
        }
        else
        {
            return true;
        }
    }    
    
    // File is on a regular file system
    else
    {
        // Rename file using the standard C function
        // This should only work for files that are on the same file system
        if (::rename(source.text(), target.text()) == 0)
        {
            return true;
        }

        int errcode = errno;
        if ((errcode != EXDEV) && (errcode != ENOTEMPTY))
        {
            forceTimeout();
            MessageBox::error(this, BOX_OK, _("Error"), _("Can't rename to target %s: %s"), target.text(),
                              strerror(errcode));
            return -1;
        }
    }

    return -1;
}


// Move files
// Return  0 to allow displaying an error message in the calling function
// Return -1 to prevent displaying an error message in the calling function
int File::fmove(const FXString& source, const FXString& target, const FXString& hsourcesize, const FXulong sourcesize,
                const FXulong tstart, const FXbool restore)
{
    return runWorker([&] { return moveItem(source, target, hsourcesize, sourcesize, tstart, restore); });
}


int File::moveItem(const FXString& source, const FXString& target, const FXString& hsourcesize, const FXulong sourcesize,
                const FXulong tstart, const FXbool restore)
{
    if (!checkpoint() || !checkBatchDestination(target))
    {
        return false;
    }

    // Source doesn't exist
    if (!xf_existfile(source))
    {
        FXString message;
        message.format(_("Source %s doesn't exist"), source.text());
        showTransferError(message);
        return -1;
    }

    // Source and target are identical
    if (xf_isidentical(target, source))
    {
        FXString message;
        message.format(_("Destination %s is identical to source"), target.text());
        showTransferError(message);
        return -1;
    }

    // Source path is included into target path
    FXString str = source + PATHSEPSTRING;
    if (target.left(str.length()) == str)
    {
        FXString message;
        message.format(_("Target %s is a sub-folder of source"), target.text());
        showTransferError(message);
        return -1;
    }

    // Target is an existing directory (don't do this in the restore case)
    FXString targetfile;
    if (!restore && xf_isdirectory(target))
    {
        targetfile = target + PATHSEPSTRING + FXPath::name(source);
    }
    else
    {
        targetfile = target;
    }

    const FXString parentPath = FXPath::directory(FXPath::absolute(targetfile));
    Destination parent;
    if (!captureDestinationDirectory(parentPath, parent))
    {
        return false;
    }

    // Source and target file are identical
    if (xf_isidentical(targetfile, source))
    {
        FXString message;
        message.format(_("Destination %s is identical to source"), targetfile.text());
        showTransferError(message);
        return -1;
    }

    setTransferLabels(_("Source: ") + source, _("Target: ") + targetfile);

    // Target file already exists
    if (xf_existfile(targetfile))
    {
        // Overwrite dialog if necessary
        if (!overwrite_all & !skip_all)
        {
            FXuint answer = getOverwriteAnswer(source, targetfile);
            switch (answer)
            {
            // Cancel
            case 0:
                onGui([&] { forceTimeout(); });
                cancelled = true;
                return false;

                break;

            // Overwrite
            case 1:
                overwrite = true;
                break;

            // Overwrite all
            case 2:
                overwrite_all = true;
                break;

            // Skip
            case 3:
                overwrite = false;
                break;

            // Skip all
            case 4:
                skip_all = true;
                break;
            }
        }
        if ((!(overwrite | overwrite_all)) | skip_all)
        {
            // Hide progress dialog and restart timer
            onGui([&] { forceTimeout(); });
            onGui([&] { restartTimeout(); });

            return true;
        }
    }

    // A rename within one file system does not transfer the source data.
    struct stat sourceInfo;
    const bool samefilesystem = xf_lstat(source.text(), &sourceInfo) == 0 &&
                                sourceInfo.st_dev == parent.device;

    if (!checkpoint() || !checkDestination(parent))
    {
        return false;
    }

    // Rename file using the standard C function
    // This should only work for files that are on the same file system
    if (::rename(source.text(), targetfile.text()) == 0)
    {
        return true;
    }

    int errcode = errno;
    if (!checkDestination(parent))
    {
        return false;
    }
    if ((errcode != EXDEV) && (errcode != ENOTEMPTY))
    {
        FXString message;
        message.format(_("Can't rename to target %s: %s"), targetfile.text(),
                          strerror(errcode));
        showTransferError(message);
        return -1;
    }

    // If files are on different file systems, use the copy/delete scheme and preserve the original date

    FXString copysize = hsourcesize;
    FXulong copybytes = sourcesize;
    FXulong copystart = tstart;
    if (samefilesystem || copybytes == 0)
    {
        const FXulong size = measureSource(source.text());
        if (!checkpoint())
        {
            return false;
        }
        copybytes = totaldataread + size;
        char sizebuf[32];
        snprintf(sizebuf, sizeof(sizebuf), "%llu", (unsigned long long)copybytes);
        copysize = xf_humansize(sizebuf);
        copystart = xf_getcurrenttime();
    }

    copyingForMove = true;
    const int ret = copyTo(source, targetfile, copysize, copybytes, copystart, false, true, parent);

    int result = ret == -2;
    if (ret == true && movedEntries.find(source) != movedEntries.end())
    {
        // Verify every copied entry before starting to remove the source tree.
        bool complete = checkDestination(parent);
        for (auto entry = movedEntries.begin(); complete && entry != movedEntries.end(); ++entry)
        {
            complete = checkpoint() && checkDestination(entry->second);
        }
        if (complete && checkpoint())
        {
            deletingMovedSource = true;
            result = removeItem(source) == true;
            deletingMovedSource = false;
        }
    }
    movedEntries.clear();
    copyingForMove = false;
    return result;
}


// Symbolic Link file (no progress dialog)
// Return  0 to allow displaying an error message in the calling function
// Return -1 to prevent displaying an error message in the calling function
int File::symlink(const FXString& source, const FXString& target)
{
    // Source doesn't exist
    if (!xf_existfile(source))
    {
        forceTimeout();
        MessageBox::error(this, BOX_OK, _("Error"), _("Source %s doesn't exist"), source.text());
        return -1;
    }

    // Source and target are identical
    if (xf_isidentical(target, source))
    {
        forceTimeout();
        MessageBox::error(this, BOX_OK, _("Error"), _("Destination %s is identical to source"), target.text());
        return -1;
    }

    // Target is an existing directory
    FXString targetfile;
    if (xf_isdirectory(target))
    {
        targetfile = target + PATHSEPSTRING + FXPath::name(source);
    }
    else
    {
        targetfile = target;
    }

    // Source and target are identical
    if (xf_isidentical(targetfile, source))
    {
        forceTimeout();
        MessageBox::error(this, BOX_OK, _("Error"), _("Destination %s is identical to source"), targetfile.text());
        return -1;
    }

    // Target already exists
    if (xf_existfile(targetfile))
    {
        // Overwrite dialog if necessary
        if (!(overwrite_all | skip_all))
        {
            FXuint answer = getOverwriteAnswer(source, targetfile);
            switch (answer)
            {
            // Cancel
            case 0:
                forceTimeout();
                return false;

                break;

            // Overwrite
            case 1:
                overwrite = true;
                break;

            // Overwrite all
            case 2:
                overwrite_all = true;
                break;

            // Skip
            case 3:
                overwrite = false;
                break;

            // Skip all
            case 4:
                skip_all = true;
                break;
            }
        }
        if ((!(overwrite | overwrite_all)) | skip_all)
        {
            return true;
        }
    }

    // Create symbolic link using the standard C function
    errno = 0;

    // Use the relative path for the symbolic link
    FXString relativepath;
    if (xf_existfile(target) && xf_isdirectory(target))
    {
        relativepath = FXPath::relative(target, source);
    }
    else
    {
        relativepath = FXPath::relative(FXPath::directory(target), source);
    }

    int ret = ::symlink(relativepath.text(), targetfile.text());

    int errcode = errno;
    if (ret == 0)
    {
        return true;
    }
    else
    {
        forceTimeout();
        if (errcode)
        {
            MessageBox::error(this, BOX_OK, _("Error"), _("Can't symlink %s: %s"), target.text(), strerror(errcode));
        }
        else
        {
            MessageBox::error(this, BOX_OK, _("Error"), _("Can't symlink %s"), target.text());
        }
        return -1;
    }
}


// Chmod a file or directory, recursively or not
// We don't process symbolic links (since their permissions cannot be changed)
//
// Note : the variable file returns the last processed file
// It can be different from the initial path, if recursive chmod is used
// (Used to fill an error message, if needed)
int File::chmod(char* path, char* file, mode_t mode, FXbool rec, const FXbool dironly, const FXbool fileonly)
{
    struct stat linfo;

    // Initialize the file variable with the initial path
    xf_strlcpy(file, path, strlen(path) + 1);

    // If it doesn't exist
    if (xf_lstat(path, &linfo))
    {
        return -1;
    }

    // If it's a symbolic link
    if (S_ISLNK(linfo.st_mode))
    {
        return 0;
    }

    if (!S_ISDIR(linfo.st_mode)) // File
    {
        if (dironly)
        {
            return 0;
        }

        // Force timeout checking for progress dialog
        checkProgressBarTimeout();

        // Give cancel button an opportunity to be clicked
        if (cancelButton)
        {
            getApp()->runModalWhileEvents(cancelButton);
        }

        // Set labels for progress dialog
        FXString label = _("Changing permissions...");
        uplabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
        label = _("File: ") + FXString(path);
        downlabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
        getApp()->repaint();

        // If cancel button was clicked, return
        if (cancelled)
        {
            return -1;
        }

        return ::chmod(path, mode);
    }
    else // Directory
    {
        if ((rec == false) && !fileonly)
        {
            // Force timeout checking for progress dialog
            checkProgressBarTimeout();

            // Give cancel button an opportunity to be clicked
            if (cancelButton)
            {
                getApp()->runModalWhileEvents(cancelButton);
            }

            // Set labels for progress dialog
            FXString label = _("Changing permissions...");
            uplabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
            label = _("Folder: ") + FXString(path);
            downlabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
            getApp()->repaint();

            // If cancel button was clicked, return
            if (cancelled)
            {
                return -1;
            }

            if (::chmod(path, mode)) // Do not change recursively
            {
                return -1;
            }
        }
        else
        {
            return rchmod(path, file, mode, dironly, fileonly); // Recursive change
        }
    }
    return 0;
}


// Recursive chmod for a directory
// We don't process symbolic links (since their permissions cannot be changed)
int File::rchmod(char* path, char* file, mode_t mode, const FXbool dironly, const FXbool fileonly)
{
    struct stat linfo;

    // Initialize the file variable with the initial path
    xf_strlcpy(file, path, strlen(path) + 1);

    // If it doesn't exist
    if (xf_lstat(path, &linfo))
    {
        return -1;
    }

    // If it's a symbolic link
    if (S_ISLNK(linfo.st_mode))
    {
        return 0;
    }

    if (!S_ISDIR(linfo.st_mode)) // File
    {
        if (dironly)
        {
            return 0;
        }

        // Force timeout checking for progress dialog
        checkProgressBarTimeout();

        // Give cancel button an opportunity to be clicked
        if (cancelButton)
        {
            getApp()->runModalWhileEvents(cancelButton);
        }

        // Set labels for progress dialog
        FXString label = _("Changing permissions...");
        uplabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
        label = _("File: ") + FXString(path);
        downlabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
        getApp()->repaint();

        // If cancel button was clicked, return
        if (cancelled)
        {
            return -1;
        }

        return ::chmod(path, mode);
    }

    DIR* dir;
    struct dirent* entry;

    if (!(dir = opendir(path)))
    {
        return -1;
    }

    for (; (entry = readdir(dir)); )
    {
        if ((entry->d_name[0] != '.') || ((entry->d_name[1] != '\0') &&
                                          ((entry->d_name[1] != '.') ||
                                           (entry->d_name[2] != '\0'))))
        {
            // Release each child's path at the end of this iteration.
            FXString path1(path);
            if (path1.right(1) != PATHSEPSTRING)
            {
                path1 += PATHSEPSTRING;
            }
            path1 += entry->d_name;

            // Modify the file variable with the new path
            xf_strlcpy(file, path1.text(), path1.length() + 1);
            if (rchmod(&path1[0], file, mode, dironly, fileonly))
            {
                closedir(dir);
                return -1;
            }
        }
    }

    if (closedir(dir))
    {
        return -1;
    }

    if (fileonly)
    {
        return 0;
    }
    else
    {
        return ::chmod(path, mode);
    }
}


// Chown a file or directory, recursively or not
// We don't follow symbolic links
//
// Note : the variable file returns the last processed file
// It can be different from the initial path, if recursive chmod is used
// (Used to fill an error message, if needed)
int File::chown(char* path, char* file, uid_t uid, gid_t gid, const FXbool rec,
                const FXbool dironly, const FXbool fileonly)
{
    struct stat linfo;

    // Initialise the file variable with the initial path
    xf_strlcpy(file, path, strlen(path) + 1);

    // If it doesn't exist
    if (xf_lstat(path, &linfo))
    {
        return -1;
    }

    if (!S_ISDIR(linfo.st_mode)) // File
    {
        if (dironly)
        {
            return 0;
        }

        // Force timeout checking for progress dialog
        checkProgressBarTimeout();

        // Give cancel button an opportunity to be clicked
        if (cancelButton)
        {
            getApp()->runModalWhileEvents(cancelButton);
        }

        // Set labels for progress dialog
        FXString label = _("Changing owner...");
        uplabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
        label = _("File: ") + FXString(path);
        downlabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
        getApp()->repaint();

        // If cancel button was clicked, return
        if (cancelled)
        {
            return -1;
        }

        if (::lchown(path, uid, gid))
        {
            return -1;
        }
    }
    else // Directory
    {
        if ((rec == false) && !fileonly)
        {
            // Force timeout checking for progress dialog
            checkProgressBarTimeout();

            // Give cancel button an opportunity to be clicked
            if (cancelButton)
            {
                getApp()->runModalWhileEvents(cancelButton);
            }

            // Set labels for progress dialog
            FXString label = _("Changing owner...");
            uplabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
            label = _("Folder: ") + FXString(path);
            downlabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
            getApp()->repaint();

            // If cancel button was clicked, return
            if (cancelled)
            {
                return -1;
            }

            if (::lchown(path, uid, gid)) // Do not change recursively
            {
                return -1;
            }
        }
        else if (rchown(path, file, uid, gid, dironly, fileonly)) // Recursive change
        {
            return -1;
        }
    }
    return 0;
}


// Recursive chown for a directory
// We don't follow symbolic links
int File::rchown(char* path, char* file, uid_t uid, gid_t gid, const FXbool dironly, const FXbool fileonly)
{
    struct stat linfo;

    // Initialise the file variable with the initial path
    xf_strlcpy(file, path, strlen(path) + 1);

    // If it doesn't exist
    if (xf_lstat(path, &linfo))
    {
        return -1;
    }

    if (!S_ISDIR(linfo.st_mode)) // file
    {
        if (dironly)
        {
            return 0;
        }

        // Force timeout checking for progress dialog
        checkProgressBarTimeout();

        // Give cancel button an opportunity to be clicked
        if (cancelButton)
        {
            getApp()->runModalWhileEvents(cancelButton);
        }

        // Set labels for progress dialog
        FXString label = _("Changing owner...");
        uplabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
        label = _("File: ") + FXString(path);
        downlabel->setText(xf_truncline(label, MAX_MESSAGE_LENGTH));
        getApp()->repaint();

        // If cancel button was clicked, return
        if (cancelled)
        {
            return -1;
        }

        return lchown(path, uid, gid);
    }

    DIR* dir;
    struct dirent* entry;

    if (!(dir = opendir(path)))
    {
        return -1;
    }

    for ( ; (entry = readdir(dir)); )
    {
        if ((entry->d_name[0] != '.') || ((entry->d_name[1] != '\0') &&
                                          ((entry->d_name[1] != '.') ||
                                           (entry->d_name[2] != '\0'))))
        {
            // Release each child's path at the end of this iteration.
            FXString path1(path);
            if (path1.right(1) != PATHSEPSTRING)
            {
                path1 += PATHSEPSTRING;
            }
            path1 += entry->d_name;
            xf_strlcpy(file, path1.text(), path1.length() + 1);
            if (rchown(&path1[0], file, uid, gid, dironly, fileonly))
            {
                closedir(dir);
                return -1;
            }
        }
    }

    if (closedir(dir))
    {
        return -1;
    }

    if (fileonly)
    {
        return 0;
    }
    else
    {
        return lchown(path, uid, gid);
    }
}


// Extract an archive in a specified directory
int File::extract(const FXString name, const FXString dir, const FXString cmd)
{
    int ret;

    // Change to the specified directory
    FXString currentdir = FXSystem::getCurrentDirectory();

    ret = chdir(dir.text());
    if (ret < 0)
    {
        int errcode = errno;
        if (errcode)
        {
            MessageBox::error(this, BOX_OK, _("Error"), _("Can't enter folder %s: %s"), dir.text(), strerror(errcode));
        }
        else
        {
            MessageBox::error(this, BOX_OK, _("Error"), _("Can't enter folder %s"), dir.text());
        }

        return 0;
    }

    // Make and show command window
    CommandWindow* cmdwin = new CommandWindow(getApp(), _("Extract archive"), cmd, 30, 80);
    cmdwin->create();
    cmdwin->setIcon(miniarchexticon);

    // The command window object deletes itself after closing the window!

    // Return to initial directory
    ret = chdir(currentdir.text());
    if (ret < 0)
    {
        int errcode = errno;
        if (errcode)
        {
            MessageBox::error(this, BOX_OK, _("Error"), _("Can't enter folder %s: %s"), currentdir.text(),
                              strerror(errcode));
        }
        else
        {
            MessageBox::error(this, BOX_OK, _("Error"), _("Can't enter folder %s"), currentdir.text());
        }

        return 0;
    }

    return 1;
}


// Create an archive
int File::archive(const FXString name, const FXString cmd)
{
    // Target file already exists
    if (xf_existfile(FXPath::dequote(name)))
    {
        FXString msg;
        msg.format(_("File %s already exists.\nOverwrite?"), name.text());
        OverwriteBox* dlg = new OverwriteBox(ownerwin, _("Confirm Overwrite"), msg, OVWBOX_SINGLE_FILE);
        FXuint answer = dlg->execute(PLACEMENT_OWNER);
        delete dlg;
        if (answer == 0)
        {
            return false;
        }
    }

    // Make and show command window
    CommandWindow* cmdwin = new CommandWindow(getApp(), _("Add to Archive "), cmd, 30, 80);
    cmdwin->create();
    cmdwin->setIcon(miniarchaddicon);

    // The command window object deletes itself after closing the window!

    return 1;
}


// Compute data size and show progress dialog
FXString File::sourcesize(const FXString src, FXulong* totalsize, const FXbool url, const FXString& target)
{
    FXString size;
    *totalsize = 0;
    totalsourcesize = 0;
    if (op == COPY || op == MOVE)
    {
        getApp()->addTimeout(this, ID_SOURCESIZE, SOURCESIZE_REFRESH_DELAY);
    }
    runWorker([&] {
        size = measureSources(src, totalsize, url, target);
        return 1;
    });
    getApp()->removeTimeout(this, ID_SOURCESIZE);
    return size;
}


FXString File::measureSources(const FXString& src, FXulong* totalsize, FXbool url, const FXString& target)
{
    // Capture the batch destination before computing sizes or processing dialog events.
    if (!target.empty() && batchDestination.path.empty())
    {
        struct stat info;
        FXString directory = FXPath::absolute(target);
        if (!url && (::stat(directory.text(), &info) != 0 || !S_ISDIR(info.st_mode)))
        {
            directory = FXPath::directory(directory);
        }
        if (!captureDestinationDirectory(directory, batchDestination))
        {
            *totalsize = 0;
            return FXString::null;
        }
    }

    // Set label
    FXString msg;

    if (op == COPY)
    {
        msg = _("Computing the size of files to copy: ");
    }
    else if (op == MOVE)
    {
        msg = _("Computing the size of files to move: ");
    }
    else // Should not happen
    {
        msg = "";
    }
    setTransferLabels(msg, FXString::null);
    FXString entries = src;
    char* save = NULL;
    const char* separator = url ? "\r\n" : "\n";

    for (char* token = entries.empty() ? NULL : strtok_r(&entries[0], separator, &save); token && checkpoint();
         token = strtok_r(NULL, separator, &save))
    {
        const FXString src_i = url ? FXURL::decode(FXURL::fileFromURL(token)) : FXString(token);

        // Only transfers between file systems need a byte total for moves.
        // Use lstat for the source so moving a symlink checks the link itself.
        if (op == MOVE && !target.empty())
        {
            FXString targetdir = xf_isdirectory(target) ? target : FXPath::directory(target);
            struct stat sourceinfo, targetinfo;
            if (xf_lstat(src_i.text(), &sourceinfo) == 0 &&
                xf_stat(targetdir.text(), &targetinfo) == 0 &&
                sourceinfo.st_dev == targetinfo.st_dev)
            {
                continue;
            }
        }

        measureSource(src_i.text(), totalsize);
    }
    if (cancelled)
    {
        return FXString::null;
    }

    char buf[64];
#if __WORDSIZE == 64
    snprintf(buf, sizeof(buf), "%lu", *totalsize);
#else
    snprintf(buf, sizeof(buf), "%llu", *totalsize);
#endif

    FXString hsourcesize = xf_humansize(buf);

    return hsourcesize;
}


#if defined(linux)
int File::mount(const FXString dir, const FXString msg, const FXString cmd)
{
    FXbool mount_messages = getApp()->reg().readUnsignedEntry("OPTIONS", "mount_messages", true);

    // Set labels for progress dialog
    uplabel->setText(msg);
    downlabel->setText(dir.text());

    // Disable signal catch (required otherwise pclose() will fail)
    getApp()->removeSignal(SIGCHLD);

    // Perform mount/unmount command
    FILE* pcmd = popen(cmd.text(), "r");
    if (!pcmd)
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("Failed command: %s"), cmd.text());
        return -1;
    }

    // Get file descriptor and set it to non-blocking
    int fd = fileno(pcmd);
    if (fd < 0)
    {
        MessageBox::error(this, BOX_OK, _("Error"), "%s", strerror(errno));
        pclose(pcmd);
        return -1;        
    }
    int ret = fcntl(fd, F_SETFL, O_NONBLOCK);
    if (ret < 0)
    {
        MessageBox::error(this, BOX_OK, _("Error"), "%s", strerror(errno));
        pclose(pcmd);
        return -1;       
    }

    // Get error message if any
    char text[256] = { 0 };
    int process_finished = 0;
    FXString buf;
    while (!process_finished)
    {
        if (fgets(text, sizeof(text), pcmd) != NULL)
        {
            buf += text;
        }
        else
        {
            if (feof(pcmd))
            {
                process_finished = 1;  // Command has completed
            }
            else
            {
                checkProgressBarTimeout();
                getApp()->repaint();
                sleep(SHOW_PROGRESSBAR_DELAY / 1000);  // Avoid busy-waiting
            }
        }
    }

    // Close process and get exit status
    int exit_status = pclose(pcmd);

    // Enable signal catch
    getApp()->addSignal(SIGINT, mainWindow, XFileExplorer::ID_QUIT);

    // Hide progress dialog
    forceTimeout();

    // An error has occurred
    if (exit_status == -1 || buf.contains("gio: not found"))
    {
        MessageBox::error(this, BOX_OK, _("Error"), "%s", buf.text());
        return -1;
    }

    // Success message
    if (mount_messages)
    {
        if (op == MOUNT)
        {
            MessageBox::information(this, BOX_OK, _("Success"), _("Folder %s was successfully mounted."), dir.text());
        }
        else
        {
            MessageBox::information(this, BOX_OK, _("Success"), _("Folder %s was successfully unmounted."), dir.text());
        }
    }
    return 1;
}


// Install / Upgrade package
int File::pkgInstall(const FXString name, const FXString cmd)
{
    // Make and show command window
    CommandWindow* cmdwin = new CommandWindow(getApp(), _("Install / Upgrade Package"), cmd, 10, 80);

    cmdwin->create();

    FXString msg;
    msg.format(_("Installing package: %s \n"), name.text());
    cmdwin->appendText(msg.text());

    // The command window object deletes itself after closing the window!

    return 1;
}


// Uninstall package
int File::pkgUninstall(const FXString name, const FXString cmd)
{
    // Make and show command window
    CommandWindow* cmdwin = new CommandWindow(getApp(), _("Uninstall Package"), cmd, 10, 80);

    cmdwin->create();

    FXString msg;
    msg.format(_("Uninstalling package: %s \n"), name.text());
    cmdwin->appendText(msg.text());

    // The command window object deletes itself after closing the window!

    return 1;
}

#endif


// Handle cancel button in progress bar dialog
long File::onCmdCancel(FXObject*, FXSelector, void*)
{
    if (worker)
    {
        std::lock_guard<std::mutex> lock(worker->mutex);
        cancelled = true;
        worker->wake.notify_all();
        if (pauseButton)
        {
            pauseButton->disable();
        }
        return 1;
    }
    cancelled = true;
    return 1;
}


long File::onProgressClose(FXObject* sender, FXSelector sel, void* ptr)
{
    if (worker)
    {
        return onCmdCancel(sender, sel, ptr);
    }
    return FXSELTYPE(sel) == SEL_CLOSE ? DialogBox::onClose(sender, sel, ptr) :
                                       DialogBox::onCmdCancel(sender, sel, ptr);
}


long File::onCmdPause(FXObject*, FXSelector, void*)
{
    if (worker && !cancelled)
    {
        std::lock_guard<std::mutex> lock(worker->mutex);
        worker->paused = !worker->paused;
        pauseButton->setText(worker->paused ? _("&Resume") : _("&Pause"));
        if (worker->paused)
        {
            getApp()->removeTimeout(this, ID_COPYSPEED);
        }
        else if (copyProgressStarted)
        {
            // Start a full sample and exclude bytes from any write that finished during pause.
            prevTotaldataread = totaldataread.load();
            getApp()->addTimeout(this, ID_COPYSPEED, COPYSPEED_DELAY);
        }
        worker->wake.notify_all();
    }
    return 1;
}


// Handle timeout for progress bar
long File::onTimeout(FXObject*, FXSelector, void*)
{
    if (progressWindow != this && (progressWindow->shown() || progressWindow->isMinimized()))
    {
        return 1;
    }
    progressWindow->show(PLACEMENT_OWNER);
    getApp()->forceRefresh();
    getApp()->flush();
    return 1;
}


// Handle timeout for source size refresh
long File::onSourceSizeRefresh(FXObject*, FXSelector, void*)
{
    char buf[MAXPATHLEN];

#if __WORDSIZE == 64
    snprintf(buf, sizeof(buf), "%lu", totalsourcesize.load());
#else
    snprintf(buf, sizeof(buf), "%llu", totalsourcesize.load());
#endif

    FXString srcsize = xf_humansize(buf);

    FXString msg;
    if (op == COPY)
    {
        msg = _("Computing the size of files to copy: ");
    }
    else if (op == MOVE)
    {
        msg = _("Computing the size of files to move: ");
    }
    else // Should not happen
    {
        msg = "";
    }

    // Update label text
    uplabel->setText(msg + srcsize);

    // Restart timeout
    getApp()->addTimeout(this, File::ID_SOURCESIZE, SOURCESIZE_REFRESH_DELAY);

    return 1;
}


// Refresh copy speed
long File::onCopySpeed(FXObject*, FXSelector, void*)
{
    if (progressbar && copyspeedSourcesize)
    {
        const FXdouble percentage = 100.0 * totaldataread.load() / copyspeedSourcesize;
        progressbar->setProgress((FXuint)FXCLAMP(0.0, percentage, 100.0));
    }
    const FXlong copied = totaldataread.load();
    // Copy speed
    char size[64];
    double copyspeed = (copied - prevTotaldataread) / (double)(COPYSPEED_DELAY / 1000.0);
       
    // Compute moving average of copy speeds
    if (numcopyspeed < NMAX_COPY_SPEED)
    {
        numcopyspeed++;
    }
    double avgcopyspeed = 0;
    for (FXuint i = numcopyspeed - 1; i > 0; i--)
    {
        vecCopyspeed[i] = vecCopyspeed[i - 1];
        avgcopyspeed += vecCopyspeed[i];
    }
    vecCopyspeed[0] = copyspeed;
    avgcopyspeed += vecCopyspeed[0];
    avgcopyspeed /= (double)numcopyspeed;
   
    // Copy speed
    snprintf(size, sizeof(size), "%f", avgcopyspeed);
    FXString hspeed = xf_humansize(size);

    // Remaining time in seconds
    FXuint remtime = avgcopyspeed > 0 && copyspeedSourcesize > (FXulong)copied ?
                     (FXuint)((copyspeedSourcesize - copied) / avgcopyspeed) : 0;
    FXString hremtime = xf_secondstotimestring(remtime);

    // Total data copied
    FXString hsize;

#if __WORDSIZE == 64
    snprintf(size, sizeof(size), "%ld", copied);
#else
    snprintf(size, sizeof(size), "%lld", copied);
#endif
    hsize = xf_humansize(size);
    snprintf(size, sizeof(size), "%s %s / %s (%s/s)", datatext.text(), hsize.text(),
             copyspeedHsourcesize.text(), hspeed.text());    
    if (datalabel)
    {
        datalabel->setText(size);
    }
    
    snprintf(size, sizeof(size), "%s %s", timetext.text(), hremtime.text());
    if (timelabel)
    {
        timelabel->setText(size);
    }

    // Restart timeout   
    prevTotaldataread = copied;
    getApp()->addTimeout(this, File::ID_COPYSPEED, COPYSPEED_DELAY);

    return 1;
}
