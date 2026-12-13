// Message box. Taken from the FOX library and slightly modified for translation purpose.
// Also added a SU button

#include "config.h"
#include "i18n.h"

#include <fx.h>
#include <fxkeys.h>
#include <FXPNGIcon.h>
#include <gio/gio.h>

#include "icons.h"
#include "xfedefs.h"
#include "xfeutils.h"
#include "startupnotification.h"
#include "XFileExplorer.h"
#include "MessageBox.h"


void MessageBox::openLink(FXWindow* owner, const FXString& url)
{
    GError* error = NULL;
    if (!g_app_info_launch_default_for_uri(url.text(), NULL, &error))
    {
        MessageBox::warning(owner, BOX_OK, _("Open Link"), _("Unable to open %s.\n\n%s"),
                            url.text(), error->message);
        g_error_free(error);
    }
}


class DesktopLinkButton : public FXButton
{
public:
    DesktopLinkButton(FXComposite* parent, const FXString& label, const FXString& uri, FXuint layout) :
        FXButton(parent, label, NULL, this, ID_LINK, BUTTON_TOOLBAR | layout), uri(uri)
    {
        setTextColor(getApp()->getSelbackColor());
        setDefaultCursor(getApp()->getDefaultCursor(DEF_HAND_CURSOR));
    }

    long handle(FXObject* sender, FXSelector selector, void* data) override
    {
        if (selector == FXSEL(SEL_COMMAND, ID_LINK))
        {
            MessageBox::openLink(getShell(), uri);
            return 1;
        }
        const long result = FXButton::handle(sender, selector, data);
        if (FXSELTYPE(selector) == SEL_PAINT)
        {
            FXDCWindow dc(this, static_cast<FXEvent*>(data));
            const FXint textWidth = labelWidth(label);
            FXint x, y, iconX, iconY;
            just_x(x, iconX, textWidth, 0);
            just_y(y, iconY, labelHeight(label), 0);
            dc.setForeground(getTextColor());
            dc.fillRectangle(x, y + getFont()->getFontAscent() + 1, textWidth, 1);
        }
        return result;
    }

private:
    enum { ID_LINK = FXButton::ID_LAST };
    FXString uri;
};


void MessageBox::about(FXWindow* owner, const FXString& title, const FXString& description, FXIcon* icon,
                       const FXString& credits, bool projectLinks)
{
    DialogBox dialog(owner, title, DECOR_TITLE | DECOR_BORDER | DECOR_STRETCHABLE | DECOR_MAXIMIZE | DECOR_CLOSE);
    auto* info = new FXHorizontalFrame(&dialog, LAYOUT_FILL_X | LAYOUT_FILL_Y);
    new FXLabel(info, FXString::null, icon, LAYOUT_CENTER_Y);
    auto* details = new FXVerticalFrame(info, LAYOUT_FILL_X | LAYOUT_FILL_Y);
    new FXLabel(details, description, NULL, JUSTIFY_CENTER_X | LAYOUT_FILL_X);
    if (projectLinks)
    {
        new DesktopLinkButton(details, "http://roland65.free.fr/xfe", "http://roland65.free.fr/xfe", LAYOUT_CENTER_X);
        new DesktopLinkButton(details, "http://sourceforge.net/projects/xfe",
                              "http://sourceforge.net/projects/xfe", LAYOUT_CENTER_X);
    }

    const FXString copyright = COPYRIGHT;
    const FXint address = copyright.find(COPYRIGHT_EMAIL);
    if (address >= 0)
    {
        auto* line = new FXHorizontalFrame(details, LAYOUT_CENTER_X, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        new FXLabel(line, copyright.left(address), NULL, LAYOUT_CENTER_Y, 0, 0, 0, 0, 0, 0, 0, 0);
        auto* mail = new DesktopLinkButton(line, COPYRIGHT_EMAIL, "mailto:" COPYRIGHT_EMAIL, LAYOUT_CENTER_Y);
        mail->setPadLeft(0);
        mail->setPadRight(0);
        new FXLabel(line, copyright.mid(address + sizeof(COPYRIGHT_EMAIL) - 1, copyright.length()), NULL,
                    LAYOUT_CENTER_Y, 0, 0, 0, 0, 0, 0, 0, 0);
    }
    else
    {
        new FXLabel(details, copyright, NULL, JUSTIFY_CENTER_X | LAYOUT_FILL_X);
    }
    if (!credits.empty())
    {
        new FXLabel(details, credits, NULL, JUSTIFY_CENTER_X | LAYOUT_FILL_X);
    }
    auto* buttons = new FXHorizontalFrame(&dialog, LAYOUT_SIDE_BOTTOM | LAYOUT_FILL_X);
    auto* ok = new FXButton(buttons, _("&OK"), NULL, &dialog, DialogBox::ID_ACCEPT,
                            BUTTON_INITIAL | BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_CENTER_X,
                            0, 0, 0, 0, 30, 30, 2, 2);
    ok->setFocus();
    dialog.execute(PLACEMENT_OWNER);
}


// Main window
extern FXMainWindow* mainWindow;


// Padding for message box buttons
#define HORZ_PAD    30
#define VERT_PAD    2

#define BOX_BUTTON_MASK    (BOX_OK | BOX_OK_CANCEL | BOX_YES_NO | BOX_YES_NO_CANCEL | BOX_QUIT_CANCEL | \
                            BOX_QUIT_SAVE_CANCEL | BOX_OK_SU | BOX_YES_NO_ALL_CANCEL)


// Map
FXDEFMAP(MessageBox) MessageBoxMap[] =
{
    FXMAPFUNC(SEL_COMMAND, MessageBox::ID_CANCEL, MessageBox::onCmdCancel),
    FXMAPFUNCS(SEL_COMMAND, MessageBox::ID_CLICKED_YES, MessageBox::ID_CLICKED_ALL, MessageBox::onCmdClicked),
    FXMAPFUNC(SEL_COMMAND, MessageBox::ID_CLICKED_SU, MessageBox::onCmdSu),
};



// Object implementation
FXIMPLEMENT(MessageBox, DialogBox, MessageBoxMap, ARRAYNUMBER(MessageBoxMap))


// Construct message box with given caption, icon, and message text
MessageBox::MessageBox(FXWindow* owner, const FXString& caption, const FXString& text, FXIcon* ic, FXuint opts,
                       FXuint textopts, int x, int y) :
    DialogBox(owner, caption, opts | DECOR_TITLE | DECOR_BORDER | DECOR_STRETCHABLE | DECOR_MAXIMIZE | DECOR_CLOSE, x,
              y, 0, 0, 0, 0, 0, 0, 4, 4)
{
    initialize(text, ic, opts & BOX_BUTTON_MASK, textopts);
}


// Construct free floating message box with given caption, icon, and message text
MessageBox::MessageBox(FXApp* a, const FXString& caption, const FXString& text, FXIcon* ic, FXuint opts,
                       FXuint textopts, int x, int y) :
    DialogBox(a, caption,
              opts | DECOR_TITLE | DECOR_BORDER | DECOR_STRETCHABLE | DECOR_MINIMIZE | DECOR_MAXIMIZE | DECOR_CLOSE, x,
              y, 0, 0, 0, 0, 0, 0, 4, 4)
{
    initialize(text, ic, opts & BOX_BUTTON_MASK, textopts);
}


// Build contents
void MessageBox::initialize(const FXString& text, FXIcon* ic, FXuint whichbuttons, FXuint textoptions)
{
    FXButton* initial;
    FXVerticalFrame* content = new FXVerticalFrame(this, LAYOUT_FILL_X | LAYOUT_FILL_Y);
    FXHorizontalFrame* info = new FXHorizontalFrame(content, LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_FILL_X | LAYOUT_FILL_Y,
                                                    0, 0, 0, 0, 10, 10, 10, 10);

    // Message text
    msg = new FXLabel(info, FXString::null, ic, textoptions);
    setText(text);

    FXHorizontalFrame* buttons = new FXHorizontalFrame(content,
                                                       LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_FILL_X | PACK_UNIFORM_WIDTH, 0,
                                                       0, 0, 0, 10, 10, 10, 10);
    if (whichbuttons == BOX_OK)
    {
        initial = new FXButton(buttons, _("&OK"), NULL, this, ID_CLICKED_OK,
                               BUTTON_INITIAL | BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT |
                               LAYOUT_CENTER_X,
                               0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        initial->setFocus();
    }
    else if (whichbuttons == BOX_OK_SU)
    {
        initial = new FXButton(buttons, _("&OK"), NULL, this, ID_CLICKED_OK,
                               BUTTON_INITIAL | BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT |
                               LAYOUT_CENTER_X,
                               0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);

        // Su button only if allowed
        FXbool root_mode = getApp()->reg().readUnsignedEntry("OPTIONS", "root_mode", TRUE);
        if (root_mode)
        {
            FXString key = getApp()->reg().readStringEntry("KEYBINDINGS", "new_root_window", "Shift-F3");
            // Space before tab is used to set the correct button height
            FXButton* btn = new FXButton(buttons, " " + TAB + _("Launch Xfe as root") + PARS(key), minixferooticon,
                                         this, ID_CLICKED_SU, BUTTON_DEFAULT | ICON_AFTER_TEXT |
                                         FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                                         0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
            FXHotKey hotkey = xf_parseaccel(key);
            btn->addHotKey(hotkey);
        }
        initial->setFocus();
    }
    else if (whichbuttons == BOX_OK_CANCEL)
    {
        initial = new FXButton(buttons, _("&Cancel"), NULL, this, ID_CLICKED_CANCEL,
                               BUTTON_INITIAL | BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT |
                               LAYOUT_CENTER_X,
                               0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        new FXButton(buttons, _("&OK"), NULL, this, ID_CLICKED_OK,
                     BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                     0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        initial->setFocus();
    }
    else if (whichbuttons == BOX_YES_NO)
    {
        initial = new FXButton(buttons, _("&No"), NULL, this, ID_CLICKED_NO,
                               BUTTON_INITIAL | BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT |
                               LAYOUT_CENTER_X,
                               0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        new FXButton(buttons, _("&Yes"), NULL, this, ID_CLICKED_YES,
                     BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                     0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        initial->setFocus();
    }
    else if (whichbuttons == BOX_YES_NO_CANCEL)
    {
        initial = new FXButton(buttons, _("&Cancel"), NULL, this, ID_CLICKED_CANCEL,
                               BUTTON_INITIAL | BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT |
                               LAYOUT_CENTER_X,
                               0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        new FXButton(buttons, _("&Yes"), NULL, this, ID_CLICKED_YES,
                     BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                     0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        new FXButton(buttons, _("&No"), NULL, this, ID_CLICKED_NO,
                     BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                     0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        initial->setFocus();
    }
    else if (whichbuttons == BOX_QUIT_CANCEL)
    {
        initial = new FXButton(buttons, _("&Cancel"), NULL, this, ID_CLICKED_CANCEL,
                               BUTTON_INITIAL | BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT |
                               LAYOUT_CENTER_X, 0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        new FXButton(buttons, _("&Quit"), NULL, this, ID_CLICKED_QUIT,
                     BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                     0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        initial->setFocus();
    }
    else if (whichbuttons == BOX_QUIT_SAVE_CANCEL)
    {
        initial = new FXButton(buttons, _("&Cancel"), NULL, this, ID_CLICKED_CANCEL,
                               BUTTON_INITIAL | BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT |
                               LAYOUT_CENTER_X, 0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        new FXButton(buttons, _("&Quit"), NULL, this, ID_CLICKED_QUIT,
                     BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                     0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        new FXButton(buttons, _("&Save"), NULL, this, ID_CLICKED_SAVE,
                     BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                     0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        initial->setFocus();
    }
    else if (whichbuttons == BOX_YES_NO_ALL_CANCEL)
    {
        initial = new FXButton(buttons, _("&Cancel"), NULL, this, ID_CLICKED_CANCEL,
                               BUTTON_INITIAL | BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP |
                               LAYOUT_LEFT | LAYOUT_CENTER_X, 0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        new FXButton(buttons, _("&Yes"), NULL, this, ID_CLICKED_YES,
                     BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                     0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        new FXButton(buttons, _("&No"), NULL, this, ID_CLICKED_NO,
                     BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                     0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        new FXButton(buttons, _("Yes for &All"), NULL, this, ID_CLICKED_ALL,
                     BUTTON_DEFAULT | FRAME_GROOVE | LAYOUT_TOP | LAYOUT_LEFT | LAYOUT_CENTER_X,
                     0, 0, 0, 0, HORZ_PAD, HORZ_PAD, VERT_PAD, VERT_PAD);
        initial->setFocus();
    }
}


// Close dialog
long MessageBox::onCmdClicked(FXObject*, FXSelector sel, void*)
{
    getApp()->stopModal(this, BOX_CLICKED_YES + (FXSELID(sel) - ID_CLICKED_YES));
    hide();
    return 1;
}


// Launch a root Xfe (su mode)
long MessageBox::onCmdSu(FXObject* sender, FXSelector sel, void*)
{
    // Close dialog
    getApp()->stopModal(this, BOX_CLICKED_SU);
    hide();

    // Wait cursor
    getApp()->beginWaitCursor();

    // Obtain preferred root authentication mode
    FXuint root_auth = getApp()->reg().readUnsignedEntry("OPTIONS", "root_auth", 0);

    // Selected item in current file panel
    int selitem = ((XFileExplorer*)mainWindow)->getCurrentPanel()->getCurrentItem();

    FXString seldir;

    // No selected item in file panel, get selected directory path
    if (selitem < 0)
    {
        seldir = ((XFileExplorer*)mainWindow)->getDirPanel()->getDirectory();
    }
    // Get selected item path name
    else
    {
        seldir = ((XFileExplorer*)mainWindow)->getCurrentPanel()->getList()->getItemPathname(selitem);
    }

    // Current directory
    FXString currdir = ((XFileExplorer*)mainWindow)->getCurrentPanel()->getDirectory();

    // Use pkexec, sudo or su to launch xfe as root
    int status;
    FXString title, cmd, command;

    // Use pkexec
    if (root_auth == 0)
    {
        // Check if pkexec exists
        if (!xf_existcommand("pkexec"))
        {
            MessageBox::error(this, BOX_OK, _("Error"),
            _("Command pkexec not found!\n\nPlease check that the pkexec package is installed (else use sudo or su root mode)"));
            getApp()->beginWaitCursor();
            return 0;
        }

        // Build command from selected directory
        cmd = getApp()->reg().readStringEntry("OPTIONS", "pkexec_cmd", DEFAULT_PKEXEC_CMD);
        cmd += " " + seldir;

#ifdef STARTUP_NOTIFICATION
        status = runcmd(cmd, "pkexec", currdir, currdir, false, "");
#else
        status = runcmd(cmd, currdir, currdir);
#endif
    }
    // Use sudo or su
    else
    {
        // sudo
        if (root_auth == 1)
        {
            title = _("Enter user password:");
            FXString sudo_cmd = getApp()->reg().readStringEntry("OPTIONS", "sudo_cmd", DEFAULT_SUDO_CMD);
            cmd = " -g 60x4 -e " + sudo_cmd;
        }
        // su
        else if (root_auth == 2)
        {
            title = _("Enter root password:");
            FXString su_cmd = getApp()->reg().readStringEntry("OPTIONS", "su_cmd", DEFAULT_SU_CMD);
            cmd = " -g 60x4 -e " + su_cmd;
        }
        else
        {
            // Should not happen
        }

        cmd += " " + seldir;

        // Get text font
        FXString fontspec = getApp()->reg().readStringEntry("SETTINGS", "textfont", DEFAULT_TEXT_FONT);
        if (fontspec.empty())
        {
            command = "st -t " + xf_quote(title) + cmd;
        }
        else
        {
            FXchar fontsize[32];
            FXFont* font = new FXFont(getApp(), fontspec);
            font->create();
            snprintf(fontsize, sizeof(fontsize), "%d", (int)(font->getSize() / 10)); // Size is in deci-points, thus divide by 10
            command = "st -t " + xf_quote(title) + " -f '" + (font->getFamily()).text() + ":pixelsize=" + fontsize +
                      "'" + cmd;
            delete font;
        }

        // Execute su or sudo command in an internal st terminal
        status = xf_runst(command);
    }

    // If error
    if (status < 0)
    {
        MessageBox::error(getApp(), BOX_OK, _("Error"), _("An error has occurred!"));
        getApp()->endWaitCursor();
        return 0;
    }

    // Wait cursor
    getApp()->endWaitCursor();

    return 1;
}


// Close dialog with a cancel
long MessageBox::onCmdCancel(FXObject* sender, FXSelector, void* ptr)
{
    return MessageBox::onCmdClicked(sender, FXSEL(SEL_COMMAND, ID_CLICKED_CANCEL), ptr);
}


// Show a modal error message
FXuint MessageBox::error(FXWindow* owner, FXuint opts, const char* caption, const char* message, ...)
{
    va_list arguments;

    va_start(arguments, message);
    MessageBox box(owner, caption, FXStringVFormat(message, arguments), bigerroricon,
                   opts | DECOR_TITLE | DECOR_BORDER);
    va_end(arguments);
    return box.execute();
}


// Show a modal error message, in free floating window
FXuint MessageBox::error(FXApp* app, FXuint opts, const char* caption, const char* message, ...)
{
    va_list arguments;

    va_start(arguments, message);
    MessageBox box(app, caption, FXStringVFormat(message, arguments), bigerroricon, opts | DECOR_TITLE | DECOR_BORDER);
    va_end(arguments);
    return box.execute();
}


// Show a modal warning message
FXuint MessageBox::warning(FXWindow* owner, FXuint opts, const char* caption, const char* message, ...)
{
    va_list arguments;

    va_start(arguments, message);
    MessageBox box(owner, caption, FXStringVFormat(message, arguments), bigwarningicon,
                   opts | DECOR_TITLE | DECOR_BORDER);
    va_end(arguments);
    return box.execute();
}


// Show a modal warning message, in free floating window
FXuint MessageBox::warning(FXApp* app, FXuint opts, const char* caption, const char* message, ...)
{
    va_list arguments;

    va_start(arguments, message);
    MessageBox box(app, caption, FXStringVFormat(message, arguments), bigwarningicon,
                   opts | DECOR_TITLE | DECOR_BORDER);
    va_end(arguments);
    return box.execute();
}


// Show a modal question dialog
FXuint MessageBox::question(FXWindow* owner, FXuint opts, const char* caption, const char* message, ...)
{
    va_list arguments;

    va_start(arguments, message);
    MessageBox box(owner, caption, FXStringVFormat(message, arguments), bigquestionicon,
                   opts | DECOR_TITLE | DECOR_BORDER);
    va_end(arguments);
    return box.execute();
}


// Show a modal question dialog, in free floating window
FXuint MessageBox::question(FXApp* app, FXuint opts, const char* caption, const char* message, ...)
{
    va_list arguments;

    va_start(arguments, message);
    MessageBox box(app, caption, FXStringVFormat(message, arguments), bigquestionicon,
                   opts | DECOR_TITLE | DECOR_BORDER);
    va_end(arguments);
    return box.execute();
}


// Show a modal information dialog
FXuint MessageBox::information(FXWindow* owner, FXuint opts, const char* caption, const char* message, ...)
{
    va_list arguments;

    va_start(arguments, message);
    MessageBox box(owner, caption, FXStringVFormat(message, arguments), biginfoicon, opts | DECOR_TITLE | DECOR_BORDER);
    va_end(arguments);
    return box.execute();
}


// Show a modal information dialog, in free floating window
FXuint MessageBox::information(FXApp* app, FXuint opts, const char* caption, const char* message, ...)
{
    va_list arguments;

    va_start(arguments, message);
    MessageBox box(app, caption, FXStringVFormat(message, arguments), biginfoicon, opts | DECOR_TITLE | DECOR_BORDER);
    va_end(arguments);
    return box.execute();
}


// Set message text
void MessageBox::setText(FXString text)
{
    // Set message text with a maximum of MAX_MESSAGE_LENGTH characters per line
    msg->setText(xf_multilines(text, MAX_MESSAGE_LENGTH));
}
