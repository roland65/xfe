// This is adapted from 'adie', a text editor found
// in the FOX library and written by Jeroen van der Zijp.

#include "config.h"
#include "i18n.h"

#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>

#include <fx.h>
#include <fxkeys.h>
#include <FXPNGIcon.h>
#include <FX88591Codec.h>
#include <FXUTF16Codec.h>

#include "xfedefs.h"
#include "icons.h"
#include "xfeutils.h"
#include "startupnotification.h"
#include "ColorSelector.h"
#include "FileDialog.h"
#include "FontDialog.h"
#include "MessageBox.h"
#include "InputDialog.h"
#include "WriteWindow.h"
#include "XFileWrite.h"

// Filter history
char FilterHistory[FILTER_HIST_SIZE][MAX_PATTERN_SIZE];
int FilterNum = 0;


FXIMPLEMENT_ABSTRACT(FXTextCommand, FXCommand, NULL, 0)

// Return size of record plus any data kept here
FXuint FXTextCommand::size() const
{
    return sizeof(FXTextCommand) + ndel + nins;
}


FXIMPLEMENT_ABSTRACT(FXTextInsert, FXTextCommand, NULL, 0)

// Insert command
FXTextInsert::FXTextInsert(FXText* txt, int p, int ni, const char* ins) : FXTextCommand(txt, p, 0, ni)
{
    if (ni < 0 || !FXMALLOC(&buffer, char, ni))
    {
        throw FXMemoryException(_("Unable to allocate undo buffer"));
    }
    if (ni)
    {
        memcpy(buffer, ins, ni);
    }
}


// Undo an insert removes the inserted text
void FXTextInsert::undo()
{
    text->removeText(pos, nins, true);
    text->setCursorPos(pos);
    text->makePositionVisible(pos);
}


// Redo an insert inserts the same old text again
void FXTextInsert::redo()
{
    text->insertText(pos, buffer, nins, true);
    text->setCursorPos(pos + nins);
    text->makePositionVisible(pos + nins);
}


FXIMPLEMENT_ABSTRACT(FXTextDelete, FXTextCommand, NULL, 0)

// Delete command
FXTextDelete::FXTextDelete(FXText* txt, int p, int nd, const char* del) : FXTextCommand(txt, p, nd, 0)
{
    if (nd < 0 || !FXMALLOC(&buffer, char, nd))
    {
        throw FXMemoryException(_("Unable to allocate undo buffer"));
    }
    if (nd)
    {
        memcpy(buffer, del, nd);
    }
}


// Undo a delete reinserts the old text
void FXTextDelete::undo()
{
    text->insertText(pos, buffer, ndel, true);
    text->setCursorPos(pos + ndel);
    text->makePositionVisible(pos + ndel);
}


// Redo a delete removes it again
void FXTextDelete::redo()
{
    text->removeText(pos, ndel, true);
    text->setCursorPos(pos);
    text->makePositionVisible(pos);
}


FXIMPLEMENT_ABSTRACT(FXTextReplace, FXTextCommand, NULL, 0)

// Replace command
FXTextReplace::FXTextReplace(FXText* txt, int p, int nd, int ni, const char* del, const char* ins) :
    FXTextCommand(txt, p, nd, ni)
{
    if (nd < 0 || ni < 0 || nd > INT_MAX - ni || !FXMALLOC(&buffer, char, nd + ni))
    {
        throw FXMemoryException(_("Unable to allocate undo buffer"));
    }
    if (nd)
    {
        memcpy(buffer, del, nd);
    }
    if (ni)
    {
        memcpy(buffer + nd, ins, ni);
    }
}


// Undo a replace reinserts the old text
void FXTextReplace::undo()
{
    text->replaceText(pos, nins, buffer, ndel, true);
    text->setCursorPos(pos + ndel);
    text->makePositionVisible(pos + ndel);
}


// Redo a replace reinserts the new text
void FXTextReplace::redo()
{
    text->replaceText(pos, ndel, buffer + ndel, nins, true);
    text->setCursorPos(pos + nins);
    text->makePositionVisible(pos + nins);
}


// Preferences class

// Map
FXDEFMAP(Preferences) PreferencesMap[] =
{
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_ACCEPT, Preferences::onCmdAccept),
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_CANCEL, Preferences::onCmdCancel),
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_TEXT_BACK, Preferences::onCmdTextBackColor),
    FXMAPFUNC(SEL_CHANGED, Preferences::ID_TEXT_BACK, Preferences::onCmdTextBackColor),
    FXMAPFUNC(SEL_UPDATE, Preferences::ID_TEXT_BACK, Preferences::onUpdTextBackColor),
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_TEXT_FORE, Preferences::onCmdTextForeColor),
    FXMAPFUNC(SEL_CHANGED, Preferences::ID_TEXT_FORE, Preferences::onCmdTextForeColor),
    FXMAPFUNC(SEL_UPDATE, Preferences::ID_TEXT_FORE, Preferences::onUpdTextForeColor),
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_TEXT_SELBACK, Preferences::onCmdTextSelBackColor),
    FXMAPFUNC(SEL_CHANGED, Preferences::ID_TEXT_SELBACK, Preferences::onCmdTextSelBackColor),
    FXMAPFUNC(SEL_UPDATE, Preferences::ID_TEXT_SELBACK, Preferences::onUpdTextSelBackColor),
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_TEXT_SELFORE, Preferences::onCmdTextSelForeColor),
    FXMAPFUNC(SEL_CHANGED, Preferences::ID_TEXT_SELFORE, Preferences::onCmdTextSelForeColor),
    FXMAPFUNC(SEL_UPDATE, Preferences::ID_TEXT_SELFORE, Preferences::onUpdTextSelForeColor),
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_TEXT_HILITEBACK, Preferences::onCmdTextHiliteBackColor),
    FXMAPFUNC(SEL_CHANGED, Preferences::ID_TEXT_HILITEBACK, Preferences::onCmdTextHiliteBackColor),
    FXMAPFUNC(SEL_UPDATE, Preferences::ID_TEXT_HILITEBACK, Preferences::onUpdTextHiliteBackColor),
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_TEXT_HILITEFORE, Preferences::onCmdTextHiliteForeColor),
    FXMAPFUNC(SEL_CHANGED, Preferences::ID_TEXT_HILITEFORE, Preferences::onCmdTextHiliteForeColor),
    FXMAPFUNC(SEL_UPDATE, Preferences::ID_TEXT_HILITEFORE, Preferences::onUpdTextHiliteForeColor),
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_TEXT_CURSOR, Preferences::onCmdTextCursorColor),
    FXMAPFUNC(SEL_CHANGED, Preferences::ID_TEXT_CURSOR, Preferences::onCmdTextCursorColor),
    FXMAPFUNC(SEL_UPDATE, Preferences::ID_TEXT_CURSOR, Preferences::onUpdTextCursorColor),
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_TEXT_NUMBACK, Preferences::onCmdTextBarColor),
    FXMAPFUNC(SEL_CHANGED, Preferences::ID_TEXT_NUMBACK, Preferences::onCmdTextBarColor),
    FXMAPFUNC(SEL_UPDATE, Preferences::ID_TEXT_NUMBACK, Preferences::onUpdTextBarColor),
    FXMAPFUNC(SEL_COMMAND, Preferences::ID_TEXT_NUMFORE, Preferences::onCmdTextNumberColor),
    FXMAPFUNC(SEL_CHANGED, Preferences::ID_TEXT_NUMFORE, Preferences::onCmdTextNumberColor),
    FXMAPFUNC(SEL_UPDATE, Preferences::ID_TEXT_NUMFORE, Preferences::onUpdTextNumberColor),
};

// Object implementation
FXIMPLEMENT(Preferences, DialogBox, PreferencesMap, ARRAYNUMBER(PreferencesMap))

// Construct
Preferences::Preferences(WriteWindow* owner) : DialogBox(owner, _("XFileWrite Preferences"),
                                                         DECOR_TITLE | DECOR_CLOSE | DECOR_BORDER | DECOR_STRETCHABLE)
{
    // Get the editor text widget from the owner
    editwin = owner;
    editor = owner->getEditor();

    // Set title
    setTitle(_("XFileWrite Preferences"));

    // Buttons
    FXHorizontalFrame* buttons = new FXHorizontalFrame(this, LAYOUT_SIDE_BOTTOM | LAYOUT_FILL_X,
                                                       0, 0, 0, 0, 10, 10, 5, 5);

    // Contents
    FXHorizontalFrame* contents = new FXHorizontalFrame(this, LAYOUT_SIDE_TOP | FRAME_NONE | LAYOUT_FILL_X |
                                                        LAYOUT_FILL_Y | PACK_UNIFORM_WIDTH);

    // Accept
    FXButton* ok = new FXButton(buttons, _("&Accept"), NULL, this, Preferences::ID_ACCEPT, FRAME_GROOVE |
                                LAYOUT_RIGHT | LAYOUT_CENTER_Y, 0, 0, 0, 0, 20, 20);
    ok->addHotKey(KEY_Return);

    // Cancel
    new FXButton(buttons, _("&Cancel"), NULL, this, Preferences::ID_CANCEL, FRAME_GROOVE | LAYOUT_RIGHT |
                 LAYOUT_CENTER_Y, 0, 0, 0, 0, 20, 20);

    // Switcher
    FXTabBook* tabbook = new FXTabBook(contents, NULL, 0, LAYOUT_FILL_X | LAYOUT_FILL_Y | LAYOUT_RIGHT);

    // First tab - Editor
    new FXTabItem(tabbook, _("&Editor"), NULL);
    FXVerticalFrame* editor = new FXVerticalFrame(tabbook, FRAME_NONE);
    FXGroupBox* group = new FXGroupBox(editor, _("Text"), GROUPBOX_TITLE_LEFT | FRAME_GROOVE | LAYOUT_FILL_X);
    FXMatrix* matrix = new FXMatrix(group, 2, MATRIX_BY_COLUMNS | LAYOUT_SIDE_TOP | LAYOUT_FILL_X | LAYOUT_FILL_Y);

    new FXLabel(matrix, _("Wrap margin:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    wrapmargin = new FXTextField(matrix, 10, NULL, 0, TEXTFIELD_NORMAL | TEXTFIELD_INTEGER | JUSTIFY_RIGHT |
                                 LAYOUT_CENTER_Y | LAYOUT_FILL_X | LAYOUT_FILL_ROW, 0, 0, 0, 0, 2, 2, 1, 1);
    int wrapcols = getApp()->reg().readIntEntry("OPTIONS", "wrapcols", 80);
    wrapmargin->setText(FXStringVal(wrapcols));

    new FXLabel(matrix, _("Tabulation size:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    tabsize = new FXTextField(matrix, 10, NULL, 0, TEXTFIELD_NORMAL | TEXTFIELD_INTEGER | JUSTIFY_RIGHT |
                              LAYOUT_CENTER_Y | LAYOUT_FILL_X | LAYOUT_FILL_ROW, 0, 0, 0, 0, 2, 2, 1, 1);
    int tabcols = getApp()->reg().readIntEntry("OPTIONS", "tabcols", 8);
    tabsize->setText(FXStringVal(tabcols));

    new FXLabel(matrix, _("Strip carriage returns:") + (FXString)"                ", NULL, JUSTIFY_LEFT |
                LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    stripcr = new FXCheckButton(matrix, FXString(" "), NULL, 0, LAYOUT_LEFT | LAYOUT_CENTER_Y |
                                LAYOUT_FILL_ROW, 0, 0, 0, 0, 0, 0, 0, 0);
    int stripreturn = getApp()->reg().readIntEntry("OPTIONS", "stripreturn", false);
    stripcr->setCheck(stripreturn);

    // Second tab - Colors
    new FXTabItem(tabbook, _("&Colors"), NULL);
    FXVerticalFrame* colors = new FXVerticalFrame(tabbook, FRAME_NONE);
    group = new FXGroupBox(colors, _("Text"), GROUPBOX_TITLE_LEFT | FRAME_GROOVE | LAYOUT_FILL_X);
    FXMatrix* matrix1 = new FXMatrix(group, 2, MATRIX_BY_COLUMNS | LAYOUT_SIDE_TOP | LAYOUT_FILL_X | LAYOUT_FILL_Y);
    group = new FXGroupBox(colors, _("Lines"), GROUPBOX_TITLE_LEFT | FRAME_GROOVE | LAYOUT_FILL_X);
    FXMatrix* matrix2 = new FXMatrix(group, 2, MATRIX_BY_COLUMNS | LAYOUT_SIDE_TOP | LAYOUT_FILL_X | LAYOUT_FILL_Y);

    new FXLabel(matrix1, _("Background:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    new ColorWell(matrix1, FXRGB(0, 0, 0), this, Preferences::ID_TEXT_BACK, LAYOUT_LEFT | LAYOUT_CENTER_Y |
                  LAYOUT_FIX_WIDTH | LAYOUT_FIX_HEIGHT | LAYOUT_FILL_ROW, 0, 0, 40, 24);

    new FXLabel(matrix1, _("Text:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    new ColorWell(matrix1, FXRGB(0, 0, 0), this, Preferences::ID_TEXT_FORE, LAYOUT_LEFT | LAYOUT_CENTER_Y |
                  LAYOUT_FIX_WIDTH | LAYOUT_FIX_HEIGHT | LAYOUT_FILL_ROW, 0, 0, 40, 24);

    new FXLabel(matrix1, _("Selected text background:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    new ColorWell(matrix1, FXRGB(0, 0, 0), this, Preferences::ID_TEXT_SELBACK, LAYOUT_LEFT | LAYOUT_CENTER_Y |
                  LAYOUT_FIX_WIDTH | LAYOUT_FIX_HEIGHT | LAYOUT_FILL_ROW, 0, 0, 40, 24);

    new FXLabel(matrix1, _("Selected text:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    new ColorWell(matrix1, FXRGB(0, 0, 0), this, Preferences::ID_TEXT_SELFORE, LAYOUT_LEFT | LAYOUT_CENTER_Y |
                  LAYOUT_FIX_WIDTH | LAYOUT_FIX_HEIGHT | LAYOUT_FILL_ROW, 0, 0, 40, 24);

    new FXLabel(matrix1, _("Highlighted text background:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    new ColorWell(matrix1, FXRGB(0, 0, 0), this, Preferences::ID_TEXT_HILITEBACK, LAYOUT_LEFT | LAYOUT_CENTER_Y |
                  LAYOUT_FIX_WIDTH | LAYOUT_FIX_HEIGHT | LAYOUT_FILL_ROW, 0, 0, 40, 24);

    new FXLabel(matrix1, _("Highlighted text:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    new ColorWell(matrix1, FXRGB(0, 0, 0), this, Preferences::ID_TEXT_HILITEFORE, LAYOUT_LEFT | LAYOUT_CENTER_Y |
                  LAYOUT_FIX_WIDTH | LAYOUT_FIX_HEIGHT | LAYOUT_FILL_ROW, 0, 0, 40, 24);

    new FXLabel(matrix1, _("Cursor:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    new ColorWell(matrix1, FXRGB(0, 0, 0), this, Preferences::ID_TEXT_CURSOR, LAYOUT_LEFT | LAYOUT_CENTER_Y |
                  LAYOUT_FIX_WIDTH | LAYOUT_FIX_HEIGHT | LAYOUT_FILL_ROW, 0, 0, 40, 24);

    new FXLabel(matrix2, _("Line numbers background:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    new ColorWell(matrix2, FXRGB(0, 0, 0), this, Preferences::ID_TEXT_NUMBACK, LAYOUT_LEFT | LAYOUT_CENTER_Y |
                  LAYOUT_FIX_WIDTH | LAYOUT_FIX_HEIGHT | LAYOUT_FILL_ROW, 0, 0, 40, 24);

    new FXLabel(matrix2, _("Line numbers foreground:"), NULL, JUSTIFY_LEFT | LAYOUT_FILL_COLUMN | LAYOUT_FILL_ROW);
    new ColorWell(matrix2, FXRGB(0, 0, 0), this, Preferences::ID_TEXT_NUMFORE, LAYOUT_LEFT | LAYOUT_CENTER_Y |
                  LAYOUT_FIX_WIDTH | LAYOUT_FIX_HEIGHT | LAYOUT_FILL_ROW, 0, 0, 40, 24);

    // Class variable initializations
    stripcr_prev = false;
    textcolor_prev = FXRGB(0, 0, 0);
    backcolor_prev = FXRGB(0, 0, 0);
    seltextcolor_prev = FXRGB(0, 0, 0);
    selbackcolor_prev = FXRGB(0, 0, 0);
    hilitetextcolor_prev = FXRGB(0, 0, 0);
    hilitebackcolor_prev = FXRGB(0, 0, 0);
    cursorcolor_prev = FXRGB(0, 0, 0);
    barcolor_prev = FXRGB(0, 0, 0);
    numbercolor_prev = FXRGB(0, 0, 0);
}


long Preferences::onCmdAccept(FXObject* sender, FXSelector sel, void* ptr)
{
    // Update preferences to their new values

    editor->setWrapColumns(FXIntVal(wrapmargin->getText()));
    getApp()->reg().writeIntEntry("OPTIONS", "wrapcols", FXIntVal(wrapmargin->getText()));

    editor->setTabColumns(FXIntVal(tabsize->getText()));
    getApp()->reg().writeIntEntry("OPTIONS", "tabcols", FXIntVal(tabsize->getText()));

    editor->setTabColumns(FXIntVal(tabsize->getText()));
    getApp()->reg().writeIntEntry("OPTIONS", "tabcols", FXIntVal(tabsize->getText()));

    editwin->setStripcr(stripcr->getCheck());
    getApp()->reg().writeIntEntry("OPTIONS", "stripreturn", stripcr->getCheck());


    // Finally, update the registry
    getApp()->reg().write();

    DialogBox::onCmdAccept(sender, sel, ptr);

    return 1;
}


long Preferences::onCmdCancel(FXObject* sender, FXSelector sel, void* ptr)
{
    // Reset preferences to their previous values

    // First tab - Editor
    wrapmargin->setText(wrapmargin_prev);
    tabsize->setText(tabsize_prev);
    stripcr->setCheck(stripcr_prev);

    // Second tab - Colors
    editor->setTextColor(textcolor_prev);
    editor->setBackColor(backcolor_prev);
    editor->setSelTextColor(seltextcolor_prev);
    editor->setSelBackColor(selbackcolor_prev);
    editor->setHiliteTextColor(hilitetextcolor_prev);
    editor->setHiliteBackColor(hilitebackcolor_prev);
    editor->setCursorColor(cursorcolor_prev);
    editor->setBarColor(barcolor_prev);
    editor->setNumberColor(numbercolor_prev);

    DialogBox::onCmdCancel(sender, sel, ptr);
    return 1;
}


// Execute dialog box modally
FXuint Preferences::execute(FXuint placement)
{
    // Save current preferences to restore them if cancel is pressed

    // First tab - Editor
    wrapmargin_prev = wrapmargin->getText();
    tabsize_prev = tabsize->getText();
    stripcr_prev = stripcr->getCheck();

    // Second tab - Colors
    textcolor_prev = editor->getTextColor();
    backcolor_prev = editor->getBackColor();
    seltextcolor_prev = editor->getSelTextColor();
    selbackcolor_prev = editor->getSelBackColor();
    hilitetextcolor_prev = editor->getHiliteTextColor();
    hilitebackcolor_prev = editor->getHiliteBackColor();
    cursorcolor_prev = editor->getCursorColor();
    barcolor_prev = editor->getBarColor();
    numbercolor_prev = editor->getNumberColor();

    // Display dialog
    create();
    show(placement);
    getApp()->refresh();
    return getApp()->runModalFor(this);
}


// Change text color
long Preferences::onCmdTextForeColor(FXObject*, FXSelector, void* ptr)
{
    editor->setTextColor((FXColor)(FXuval)ptr);
    return 1;
}


// Update text color
long Preferences::onUpdTextForeColor(FXObject* sender, FXSelector, void*)
{
    FXColor color = editor->getTextColor();

    sender->handle(this, FXSEL(SEL_COMMAND, ID_SETINTVALUE), (void*)&color);
    return 1;
}


// Change text background color
long Preferences::onCmdTextBackColor(FXObject*, FXSelector, void* ptr)
{
    editor->setBackColor((FXColor)(FXuval)ptr);
    return 1;
}


// Update background color
long Preferences::onUpdTextBackColor(FXObject* sender, FXSelector, void*)
{
    FXColor color = editor->getBackColor();

    sender->handle(this, FXSEL(SEL_COMMAND, ID_SETINTVALUE), (void*)&color);
    return 1;
}


// Change selected text foreground color
long Preferences::onCmdTextSelForeColor(FXObject*, FXSelector, void* ptr)
{
    editor->setSelTextColor((FXColor)(FXuval)ptr);
    return 1;
}


// Update selected text foregoround color
long Preferences::onUpdTextSelForeColor(FXObject* sender, FXSelector, void*)
{
    FXColor color = editor->getSelTextColor();

    sender->handle(this, FXSEL(SEL_COMMAND, ID_SETINTVALUE), (void*)&color);
    return 1;
}


// Change selected text background color
long Preferences::onCmdTextSelBackColor(FXObject*, FXSelector, void* ptr)
{
    editor->setSelBackColor((FXColor)(FXuval)ptr);
    return 1;
}


// Update selected text background color
long Preferences::onUpdTextSelBackColor(FXObject* sender, FXSelector, void*)
{
    FXColor color = editor->getSelBackColor();

    sender->handle(this, FXSEL(SEL_COMMAND, ID_SETINTVALUE), (void*)&color);
    return 1;
}


// Change hilight text color
long Preferences::onCmdTextHiliteForeColor(FXObject*, FXSelector, void* ptr)
{
    editor->setHiliteTextColor((FXColor)(FXuval)ptr);
    return 1;
}


// Update hilight text color
long Preferences::onUpdTextHiliteForeColor(FXObject* sender, FXSelector, void*)
{
    FXColor color = editor->getHiliteTextColor();

    sender->handle(this, FXSEL(SEL_COMMAND, ID_SETINTVALUE), (void*)&color);
    return 1;
}


// Change hilight text background color
long Preferences::onCmdTextHiliteBackColor(FXObject*, FXSelector, void* ptr)
{
    editor->setHiliteBackColor((FXColor)(FXuval)ptr);
    return 1;
}


// Update hilight text background color
long Preferences::onUpdTextHiliteBackColor(FXObject* sender, FXSelector, void*)
{
    FXColor color = editor->getHiliteBackColor();

    sender->handle(this, FXSEL(SEL_COMMAND, ID_SETINTVALUE), (void*)&color);
    return 1;
}


// Change cursor color
long Preferences::onCmdTextCursorColor(FXObject*, FXSelector, void* ptr)
{
    editor->setCursorColor((FXColor)(FXuval)ptr);
    return 1;
}


// Update cursor color
long Preferences::onUpdTextCursorColor(FXObject* sender, FXSelector, void*)
{
    FXColor color = editor->getCursorColor();

    sender->handle(sender, FXSEL(SEL_COMMAND, FXWindow::ID_SETINTVALUE), (void*)&color);
    return 1;
}


// Change line numbers background color
long Preferences::onCmdTextBarColor(FXObject*, FXSelector, void* ptr)
{
    editor->setBarColor((FXColor)(FXuval)ptr);
    return 1;
}


// Update line numbers background color
long Preferences::onUpdTextBarColor(FXObject* sender, FXSelector, void*)
{
    FXColor color = editor->getBarColor();

    sender->handle(this, FXSEL(SEL_COMMAND, ID_SETINTVALUE), (void*)&color);
    return 1;
}


// Change line numbers color
long Preferences::onCmdTextNumberColor(FXObject*, FXSelector, void* ptr)
{
    editor->setNumberColor((FXColor)(FXuval)ptr);
    return 1;
}


// Update line numbers color
long Preferences::onUpdTextNumberColor(FXObject* sender, FXSelector, void*)
{
    FXColor color = editor->getNumberColor();

    sender->handle(this, FXSEL(SEL_COMMAND, ID_SETINTVALUE), (void*)&color);
    return 1;
}


// FOX lays out visual rows. The gutter and status bar count newline-delimited lines.
class WriteText : public FXText
{
    struct LinePosition
    {
        FXint offset = 0;
        FXint number = 1;
    };

    mutable LinePosition gutterPosition;
    mutable LinePosition cursorPosition;
    FXint lines = 1;

    FXint lineAt(FXint pos, LinePosition& cached) const
    {
        if (pos >= cached.offset)
        {
            cached.number += countLines(cached.offset, pos);
        }
        else
        {
            cached.number -= countLines(pos, cached.offset);
        }
        cached.offset = pos;
        return cached.number;
    }

protected:
    void drawNumbers(FXDCWindow& dc, FXint x, FXint y, FXint w, FXint h) const override
    {
        if (!(getTextStyle() & TEXT_WORDWRAP))
        {
            FXText::drawNumbers(dc, x, y, w, h);
            return;
        }

        dc.setForeground(barColor);
        dc.fillRectangle(x, y, w, h);
        dc.setForeground(numberColor);
        dc.setFont(font);

        const FXint rowHeight = font->getFontHeight();
        const FXint top = margintop + pos_y + toprow * rowHeight;
        const FXint first = FXMAX(0, (y - top) / rowHeight);
        const FXint end = FXMIN(FXMIN(nvisrows, nrows - toprow), (y + h - top) / rowHeight + 1);
        if (first >= end)
        {
            return;
        }

        FXint pos = visrows[first];
        FXint number = lineAt(pos, gutterPosition);
        for (FXint row = first; row < end; ++row)
        {
            const FXint start = visrows[row];
            number += countLines(pos, start);
            pos = start;
            if (start == 0 || getByte(start - 1) == '\n')
            {
                const FXString label = FXStringVal(number);
                dc.drawText(barwidth - font->getTextWidth(label.text(), label.length()),
                            top + row * rowHeight + font->getFontAscent(), label.text(), label.length());
            }
        }
    }

public:
    WriteText(FXComposite* parent, FXObject* target, FXSelector selector) :
        FXText(parent, target, selector, LAYOUT_FILL_X | LAYOUT_FILL_Y | TEXT_FIXEDWRAP)
    {
    }

    long handle(FXObject* sender, FXSelector sel, void* ptr) override
    {
        if (FXSELTYPE(sel) == SEL_MOUSEWHEEL)
        {
            const auto* event = static_cast<const FXEvent*>(ptr);
            if ((event->state & (CONTROLMASK | ALTMASK | METAMASK)) == CONTROLMASK && event->code)
            {
                const FXuint command = event->code > 0 ? WriteWindow::ID_ZOOM_IN : WriteWindow::ID_ZOOM_OUT;
                return target->handle(this, FXSEL(SEL_COMMAND, command), NULL);
            }
        }
        return FXText::handle(sender, sel, ptr);
    }

    void resetLineNumbers()
    {
        lines = countLines(0, getLength()) + 1;
        gutterPosition = LinePosition();
        cursorPosition = LinePosition();
        update(0, 0, barwidth, getHeight());
    }

    void updateLineNumbers(FXint pos, const FXchar* inserted, FXint ins, const FXchar* deleted, FXint del)
    {
        for (FXint i = 0; i < ins; ++i)
        {
            lines += inserted[i] == '\n';
        }
        for (FXint i = 0; i < del; ++i)
        {
            lines -= deleted[i] == '\n';
        }
        if (pos < gutterPosition.offset)
        {
            gutterPosition = LinePosition();
        }
        if (pos < cursorPosition.offset)
        {
            cursorPosition = LinePosition();
        }
        if (barwidth)
        {
            update(0, 0, barwidth, getHeight());
        }
    }

    FXint getNumLines() const { return lines; }
    FXint getCursorLine() const { return lineAt(getCursorPos(), cursorPosition); }
};


// A document tab uses FOX's trailing icon as a separate mouse target.
class DocumentTab : public FXTabItem
{
    FXDECLARE(DocumentTab)

    WriteWindow* owner = NULL;
    bool closePressed = false;

    bool overCloseIcon(const FXEvent& event)
    {
        if (!icon)
        {
            return false;
        }

        FXint textX, textY, iconX, iconY;
        const FXint iconWidth = icon->getWidth();
        const FXint iconHeight = icon->getHeight();
        just_x(textX, iconX, labelWidth(label), iconWidth);
        just_y(textY, iconY, labelHeight(label), iconHeight);
        return event.win_x >= iconX && event.win_x < iconX + iconWidth &&
               event.win_y >= iconY && event.win_y < iconY + iconHeight;
    }

protected:
    DocumentTab() {}

public:
    DocumentTab(FXTabBook* book, WriteWindow* window) :
        FXTabItem(book, FXString::null, minicloseicon, (TAB_TOP_NORMAL & ~ICON_BEFORE_TEXT) | ICON_AFTER_TEXT),
        owner(window)
    {
    }

    long onLeftBtnPress(FXObject* sender, FXSelector sel, void* ptr)
    {
        if (isEnabled() && overCloseIcon(*static_cast<FXEvent*>(ptr)))
        {
            closePressed = true;
            grab();
            return 1;
        }
        return FXTabItem::onLeftBtnPress(sender, sel, ptr);
    }

    long onLeftBtnRelease(FXObject* sender, FXSelector sel, void* ptr)
    {
        if (closePressed)
        {
            closePressed = false;
            ungrab();
            if (overCloseIcon(*static_cast<FXEvent*>(ptr)))
            {
                owner->handle(this, FXSEL(SEL_COMMAND, WriteWindow::ID_CLOSE_TAB), NULL);
            }
            return 1;
        }
        return FXTabItem::onLeftBtnRelease(sender, sel, ptr);
    }

    long onUngrabbed(FXObject* sender, FXSelector sel, void* ptr)
    {
        closePressed = false;
        return FXTabItem::onUngrabbed(sender, sel, ptr);
    }
};


FXDEFMAP(DocumentTab) DocumentTabMap[] =
{
    FXMAPFUNC(SEL_LEFTBUTTONPRESS, 0, DocumentTab::onLeftBtnPress),
    FXMAPFUNC(SEL_LEFTBUTTONRELEASE, 0, DocumentTab::onLeftBtnRelease),
    FXMAPFUNC(SEL_UNGRABBED, 0, DocumentTab::onUngrabbed),
};

FXIMPLEMENT(DocumentTab, FXTabItem, DocumentTabMap, ARRAYNUMBER(DocumentTabMap))


// WriteWindow class


// Map
FXDEFMAP(WriteWindow) WriteWindowMap[] =
{
    FXMAPFUNC(SEL_UPDATE, 0, WriteWindow::onUpdateTitle),
    FXMAPFUNC(SEL_FOCUSIN, 0, WriteWindow::onFocusIn),
    FXMAPFUNCS(SEL_COMMAND, WriteWindow::ID_ZOOM_OUT, WriteWindow::ID_ZOOM_RESET, WriteWindow::onCmdZoom),
    FXMAPFUNCS(SEL_UPDATE, WriteWindow::ID_ZOOM_OUT, WriteWindow::ID_ZOOM_RESET, WriteWindow::onUpdZoom),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_ABOUT, WriteWindow::onCmdAbout),
    FXMAPFUNC(SEL_SIGNAL, WriteWindow::ID_HARVEST, WriteWindow::onSigHarvest),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_NEW, WriteWindow::onCmdNew),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_CLOSE, WriteWindow::onCmdCloseTab),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_CLOSE_TAB, WriteWindow::onCmdCloseTab),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_SELECT_TAB, WriteWindow::onCmdSelectTab),
    FXMAPFUNCS(SEL_COMMAND, WriteWindow::ID_NEXT_TAB, WriteWindow::ID_PREVIOUS_TAB, WriteWindow::onCmdCycleTab),
    FXMAPFUNC(SEL_KEYPRESS, 0, WriteWindow::onKeyPress),
    FXMAPFUNC(SEL_KEYPRESS, WriteWindow::ID_TEXT, WriteWindow::onEditorKeyPress),
    FXMAPFUNCS(SEL_COMMAND, WriteWindow::ID_EDITOR_FIRST, WriteWindow::ID_EDITOR_LAST, WriteWindow::onEditorCommand),
    FXMAPFUNCS(SEL_UPDATE, WriteWindow::ID_EDITOR_FIRST, WriteWindow::ID_EDITOR_LAST, WriteWindow::onEditorCommand),
    FXMAPFUNCS(SEL_COMMAND, WriteWindow::ID_UNDO_FIRST, WriteWindow::ID_UNDO_LAST, WriteWindow::onUndoCommand),
    FXMAPFUNCS(SEL_UPDATE, WriteWindow::ID_UNDO_FIRST, WriteWindow::ID_UNDO_LAST, WriteWindow::onUndoCommand),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_OPEN, WriteWindow::onCmdOpen),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_OPEN_RECENT, WriteWindow::onCmdOpenRecent),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_SAVE, WriteWindow::onCmdSave),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_SAVEAS, WriteWindow::onCmdSaveAs),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_FONT, WriteWindow::onCmdFont),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_PRINT, WriteWindow::onCmdPrint),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_TOGGLE_WRAP, WriteWindow::onUpdWrap),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_TOGGLE_WRAP, WriteWindow::onCmdWrap),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_TOGGLE_LINES_NUM, WriteWindow::onCmdLinesNum),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_TOGGLE_LINES_NUM, WriteWindow::onUpdLinesNum),
    FXMAPFUNC(SEL_INSERTED, WriteWindow::ID_TEXT, WriteWindow::onTextInserted),
    FXMAPFUNC(SEL_REPLACED, WriteWindow::ID_TEXT, WriteWindow::onTextReplaced),
    FXMAPFUNC(SEL_DELETED, WriteWindow::ID_TEXT, WriteWindow::onTextDeleted),
    FXMAPFUNC(SEL_RIGHTBUTTONRELEASE, WriteWindow::ID_TEXT, WriteWindow::onTextRightMouse),
    FXMAPFUNC(SEL_DND_MOTION, WriteWindow::ID_TEXT, WriteWindow::onEditDNDMotion),
    FXMAPFUNC(SEL_DND_DROP, WriteWindow::ID_TEXT, WriteWindow::onEditDNDDrop),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_OVERSTRIKE, WriteWindow::onUpdOverstrike),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_NUM_ROWS, WriteWindow::onUpdNumRows),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_CURSOR_LINE, WriteWindow::onCmdCursorLine),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_CURSOR_LINE, WriteWindow::onUpdCursorLine),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_PREFERENCES, WriteWindow::onCmdMorePrefs),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_SEARCH, WriteWindow::onCmdSearch),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_REPLACE, WriteWindow::onCmdReplace),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_SEARCH_FORW_SEL, WriteWindow::onCmdSearchSel),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_SEARCH_BACK_SEL, WriteWindow::onCmdSearchSel),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_GOTO_LINE, WriteWindow::onCmdGotoLine),
    FXMAPFUNCS(SEL_UPDATE, WriteWindow::ID_TAB_1, WriteWindow::ID_TAB_50, WriteWindow::onUpdTabMenu),
    FXMAPFUNCS(SEL_COMMAND, WriteWindow::ID_TAB_1, WriteWindow::ID_TAB_50, WriteWindow::onCmdTabMenu),
    FXMAPFUNC(SEL_COMMAND, WriteWindow::ID_TOGGLE_STATUS_BAR, WriteWindow::onCmdStatusBar),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_TOGGLE_STATUS_BAR, WriteWindow::onUpdStatusBar),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_CLOSE, WriteWindow::onUpdDocument),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_PRINT, WriteWindow::onUpdDocument),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_SEARCH, WriteWindow::onUpdDocument),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_SEARCH_FORW_SEL, WriteWindow::onUpdDocument),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_SEARCH_BACK_SEL, WriteWindow::onUpdDocument),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_GOTO_LINE, WriteWindow::onUpdDocument),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_SAVE, WriteWindow::onUpdSave),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_SAVEAS, WriteWindow::onUpdReadOnly),
    FXMAPFUNC(SEL_UPDATE, WriteWindow::ID_REPLACE, WriteWindow::onUpdReadOnly),
};


// Object implementation
FXIMPLEMENT(WriteWindow, FXMainWindow, WriteWindowMap, ARRAYNUMBER(WriteWindowMap))

// Construct the editor window
WriteWindow::WriteWindow(XFileWrite* a, const FXString& file, const FXbool _readonly) :
    FXMainWindow(a, "XFileWrite", NULL, NULL, DECOR_TITLE | DECOR_MINIMIZE |
                 DECOR_MAXIMIZE | DECOR_CLOSE | DECOR_BORDER | DECOR_STRETCHABLE), mrufiles(a)
{
    FXHotKey hotkey;
    FXString key;

    getApp()->window = this;

    // Default font
    font = NULL;

    // Application icons
    setIcon(xfwicon);

    // Status bar
    statusbar = new FXStatusBar(this, LAYOUT_SIDE_BOTTOM | LAYOUT_FILL_X | STATUSBAR_WITH_DRAGCORNER | FRAME_NONE);

    // Make menu bar
    menubar = new FXMenuBar(this, LAYOUT_DOCK_NEXT | LAYOUT_SIDE_TOP | LAYOUT_FILL_X | FRAME_NONE);

    // Sites where to dock
    FXDockSite* topdock = new FXDockSite(this, LAYOUT_SIDE_TOP | LAYOUT_FILL_X);
    new FXDockSite(this, LAYOUT_SIDE_BOTTOM | LAYOUT_FILL_X);
    new FXDockSite(this, LAYOUT_SIDE_LEFT | LAYOUT_FILL_Y);
    new FXDockSite(this, LAYOUT_SIDE_RIGHT | LAYOUT_FILL_Y);

    // Toolbar
    dragshell = new FXToolBarShell(this, FRAME_NONE);
    toolbar = new FXToolBar(topdock, dragshell,
                            LAYOUT_DOCK_NEXT | LAYOUT_SIDE_TOP | LAYOUT_FILL_X | LAYOUT_FILL_Y | FRAME_NONE);
    new FXToolBarGrip(toolbar, toolbar, FXToolBar::ID_TOOLBARGRIP, TOOLBARGRIP_DOUBLE);

    // File menu
    filemenu = new FXMenuPane(this);
    new FXMenuTitle(menubar, _("&File"), NULL, filemenu);

    // Edit Menu
    editmenu = new FXMenuPane(this);
    new FXMenuTitle(menubar, _("&Edit"), NULL, editmenu);

    // View menu
    viewmenu = new FXMenuPane(this);
    new FXMenuTitle(menubar, _("&View"), NULL, viewmenu);

    // Search Menu
    searchmenu = new FXMenuPane(this);
    new FXMenuTitle(menubar, _("&Search"), NULL, searchmenu);

    // Preferences Menu
    prefsmenu = new FXMenuPane(this);
    new FXMenuTitle(menubar, _("&Preferences"), NULL, prefsmenu);

    // Tabs menu
    tabsmenu = new FXMenuPane(this);
    new FXMenuTitle(menubar, _("&Tabs"), NULL, tabsmenu);

    // Help menu
    helpmenu = new FXMenuPane(this);
    new FXMenuTitle(menubar, _("&Help"), NULL, helpmenu, LAYOUT_LEFT);

    tabbook = new FXTabBook(this, this, ID_SELECT_TAB, TABBOOK_NORMAL | LAYOUT_FILL_X | LAYOUT_FILL_Y);
    addDocument(file, _readonly);

    getAccelTable()->addAccel(xf_parseaccel("Ctrl-Tab"), this, FXSEL(SEL_COMMAND, ID_NEXT_TAB));
    getAccelTable()->addAccel(xf_parseaccel("Ctrl-Shift-Tab"), this, FXSEL(SEL_COMMAND, ID_PREVIOUS_TAB));

    // Show insert mode in status bar
    FXLabel* overstrike = new FXLabel(statusbar, FXString::null, NULL, LAYOUT_RIGHT | LAYOUT_CENTER_Y, 0, 0, 0, 0, 2, 2,
                                      1, 1);
    overstrike->setTarget(this);
    overstrike->setSelector(ID_OVERSTRIKE);

    // Show size of text in status bar
    FXTextField* numchars = new FXTextField(statusbar, 7, this, ID_NUM_ROWS,
                                            TEXTFIELD_NORMAL | TEXTFIELD_READONLY | JUSTIFY_RIGHT | LAYOUT_RIGHT |
                                            LAYOUT_CENTER_Y, 0, 0, 0, 0, 2, 2, 1, 1);
    numchars->setBackColor(statusbar->getBackColor());

    // Caption before number
    new FXLabel(statusbar, _("  Lines:"), NULL, LAYOUT_RIGHT | LAYOUT_CENTER_Y);

    // Show column number in status bar
    FXTextField* columnno = new FXTextField(statusbar, 7, this, ID_EDITOR_FIRST + FXText::ID_CURSOR_COLUMN,
                                            TEXTFIELD_NORMAL | JUSTIFY_RIGHT | LAYOUT_RIGHT | LAYOUT_CENTER_Y, 0, 0, 0, 0, 2, 2, 1, 1);
    columnno->setBackColor(statusbar->getBackColor());

    // Caption before number
    new FXLabel(statusbar, _("  Col:"), NULL, LAYOUT_RIGHT | LAYOUT_CENTER_Y);

    // Show line number in status bar
    FXTextField* rowno = new FXTextField(statusbar, 7, this, ID_CURSOR_LINE,
                                         TEXTFIELD_NORMAL | JUSTIFY_RIGHT | LAYOUT_RIGHT | LAYOUT_CENTER_Y, 0, 0, 0, 0, 2, 2, 1, 1);
    rowno->setBackColor(statusbar->getBackColor());

    // Caption before number
    new FXLabel(statusbar, _("  Line:"), NULL, LAYOUT_RIGHT | LAYOUT_CENTER_Y);

    // Toolbar buttons: File manipulation
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "new", "Ctrl-N");
    new FXButton(toolbar, TAB + _("New") + PARS(key) + TAB + _("Create new document.") + PARS(key), mininewfileicon,
                 this,
                 ID_NEW, ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "open", "Ctrl-O");
    new FXButton(toolbar, TAB + _("Open") + PARS(key) + TAB + _("Open document file.") + PARS(key), minifileopenicon,
                 this,
                 ID_OPEN, ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "save", "Ctrl-S");
    new FXButton(toolbar, TAB + _("Save") + PARS(key) + TAB + _("Save document.") + PARS(key), minisavefileicon, this,
                 ID_SAVE, ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "close", "Ctrl-W");
    new FXButton(toolbar, TAB + _("Close") + PARS(key) + TAB + _("Close document file.") + PARS(key), miniclosefileicon,
                 this,
                 ID_CLOSE, ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    // Spacer
    new FXSeparator(toolbar, SEPARATOR_GROOVE);

    // Toolbar buttons: Print and Quit
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "print", "Ctrl-P");
    new FXButton(toolbar, TAB + _("Print") + PARS(key) + TAB + _("Print document.") + PARS(key), miniprinticon, this,
                 ID_PRINT, ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "quit", "Ctrl-Q");
    new FXButton(toolbar, TAB + _("Quit") + PARS(key) + TAB + _("Quit X File Write.") + PARS(key), miniquiticon,
                 getApp(),
                 XFileWrite::ID_CLOSEALL,
                 ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    // Spacer
    new FXSeparator(toolbar, SEPARATOR_GROOVE);

    // Toolbar buttons: Editing
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "copy", "Ctrl-C");
    new FXButton(toolbar, TAB + _("Copy") + PARS(key) + TAB + _("Copy selection to clipboard.") + PARS(key),
                 minicopyicon, this, ID_EDITOR_FIRST + FXText::ID_COPY_SEL,
                 ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "cut", "Ctrl-X");
    cut = new FXButton(toolbar, TAB + _("Cut") + PARS(key) + TAB + _("Cut selection to clipboard.") + PARS(key),
                       minicuticon, this, ID_EDITOR_FIRST + FXText::ID_CUT_SEL,
                       ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "paste", "Ctrl-V");
    paste = new FXButton(toolbar, TAB + _("Paste") + PARS(key) + TAB + _("Paste clipboard.") + PARS(key), minipasteicon,
                         this, ID_EDITOR_FIRST + FXText::ID_PASTE_SEL,
                         ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    // Spacer
    new FXSeparator(toolbar, SEPARATOR_GROOVE);

    // Goto line
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "goto_line", "Ctrl-L");
    new FXButton(toolbar, TAB + _("Goto Line") + PARS(key) + TAB + _("Goto line number."), minigotoicon, this,
                 WriteWindow::ID_GOTO_LINE,
                 ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    // Spacer
    new FXSeparator(toolbar, SEPARATOR_GROOVE);

    // Undo/redo
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "undo", "Ctrl-Z");
    new FXButton(toolbar, TAB + _("Undo") + PARS(key) + TAB + _("Undo last change.") + PARS(key), miniundoicon,
                 this, ID_UNDO_FIRST + FXUndoList::ID_UNDO,
                 ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "redo", "Ctrl-Y");
    new FXButton(toolbar, TAB + _("Redo") + PARS(key) + TAB + _("Redo last undo.") + PARS(key), miniredoicon,
                 this, ID_UNDO_FIRST + FXUndoList::ID_REDO,
                 ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    // Spacer
    new FXSeparator(toolbar, SEPARATOR_GROOVE);

    // Search
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "search", "Ctrl-F");
    new FXButton(toolbar, TAB + _("Search") + PARS(key) + TAB + _("Search text.") + PARS(key), minisearchicon, this,
                 WriteWindow::ID_SEARCH,
                 ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "search_prev", "Ctrl-Shift-G");
    new FXButton(toolbar,
                 TAB + _("Search Selection Backward") + PARS(key) + TAB + _("Search backward for selected text.") +
                 PARS(key),
                 minisearchprevicon, this, WriteWindow::ID_SEARCH_BACK_SEL,
                 ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "search_next", "Ctrl-G");
    new FXButton(toolbar,
                 TAB + _("Search Selection Forward") + PARS(key) + TAB + _("Search forward for selected text.") +
                 PARS(key),
                 minisearchnexticon, this, WriteWindow::ID_SEARCH_FORW_SEL,
                 ICON_ABOVE_TEXT | BUTTON_TOOLBAR | FRAME_GROOVE | LAYOUT_CENTER_Y | LAYOUT_LEFT);

    // Spacer
    new FXSeparator(toolbar, SEPARATOR_GROOVE);

    // Preferences
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "word_wrap", "Ctrl-K");
    new FXToggleButton(toolbar, TAB + _("Word Wrap On") + PARS(key) + TAB + _("Set word wrap on.") + PARS(key),
                       TAB + _("Word Wrap Off") + PARS(key) + TAB + _("Set word wrap off.") + PARS(key),
                       miniwrapofficon, miniwraponicon, this, ID_TOGGLE_WRAP,
                       BUTTON_TOOLBAR | LAYOUT_LEFT | ICON_BEFORE_TEXT);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "line_numbers", "Ctrl-T");
    new FXToggleButton(toolbar, TAB + _("Show Line Numbers") + PARS(key) + TAB + _("Show line numbers.") + PARS(key),
                       TAB + _("Hide Line Numbers") + PARS(key) + TAB + _("Hide line numbers.") + PARS(key),
                       minihidenumbersicon, minishownumbersicon, this, ID_TOGGLE_LINES_NUM,
                       BUTTON_TOOLBAR | LAYOUT_LEFT | ICON_BEFORE_TEXT);


    // Spacer
    new FXSeparator(toolbar, SEPARATOR_GROOVE);

    const FXuint zoomButtonStyle = BUTTON_TOOLBAR | LAYOUT_LEFT | ICON_BEFORE_TEXT;
    new FXButton(toolbar, TAB + _("Zoom Out") + PARS("Ctrl-"), minizoomouticon, this,
                 ID_ZOOM_OUT, zoomButtonStyle);
    new FXButton(toolbar, TAB + _("Zoom In") + PARS("Ctrl+"), minizoominicon, this,
                 ID_ZOOM_IN, zoomButtonStyle);
    new FXButton(toolbar, TAB + _("Reset Zoom") + PARS("Ctrl-0"), minizoom100icon, this,
                 ID_ZOOM_RESET, zoomButtonStyle);

    // File Menu entries
    FXMenuCommand* mc = NULL;
    FXString text;

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "new", "Ctrl-N");
    text = _("&New") + TABS(key) + _("Create new document.") + PARS(key);
    mc = new FXMenuCommand(filemenu, text, mininewfileicon, this, ID_NEW);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "open", "Ctrl-O");
    text = _("&Open...") + TABS(key) + _("Open document file.") + PARS(key);
    mc = new FXMenuCommand(filemenu, text, minifileopenicon, this, ID_OPEN);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "save", "Ctrl-S");
    text = _("&Save") + TABS(key) + _("Save changes to file.") + PARS(key);
    mc = new FXMenuCommand(filemenu, text, minisavefileicon, this, ID_SAVE);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    new FXMenuCommand(filemenu, _("Save &As...") + TAB2 + _("Save document to another file."),
                      minisaveasicon, this, ID_SAVEAS);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "close", "Ctrl-W");
    text = _("&Close") + TABS(key) + _("Close document.") + PARS(key);
    mc = new FXMenuCommand(filemenu, text, miniclosefileicon, this, ID_CLOSE);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    new FXMenuSeparator(filemenu);
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "print", "Ctrl-P");
    text = _("&Print...") + TABS(key) + _("Print document.") + PARS(key);
    mc = new FXMenuCommand(filemenu, text, miniprinticon, this, ID_PRINT);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    // Recent file menu; this automatically hides if there are no files
    FXMenuSeparator* sep1 = new FXMenuSeparator(filemenu);
    sep1->setTarget(&mrufiles);
    sep1->setSelector(FXRecentFiles::ID_ANYFILES);
    new FXMenuCommand(filemenu, FXString::null, NULL, &mrufiles, FXRecentFiles::ID_FILE_1);
    new FXMenuCommand(filemenu, FXString::null, NULL, &mrufiles, FXRecentFiles::ID_FILE_2);
    new FXMenuCommand(filemenu, FXString::null, NULL, &mrufiles, FXRecentFiles::ID_FILE_3);
    new FXMenuCommand(filemenu, FXString::null, NULL, &mrufiles, FXRecentFiles::ID_FILE_4);
    new FXMenuCommand(filemenu, FXString::null, NULL, &mrufiles, FXRecentFiles::ID_FILE_5);
    new FXMenuCommand(filemenu, _("&Clear Recent Files"), NULL, &mrufiles, FXRecentFiles::ID_CLEAR);
    FXMenuSeparator* sep2 = new FXMenuSeparator(filemenu);
    sep2->setTarget(&mrufiles);
    sep2->setSelector(FXRecentFiles::ID_ANYFILES);

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "quit", "Ctrl-Q");
    text = _("&Quit") + TABS(key) + _("Quit X File Write.") + PARS(key);
    mc = new FXMenuCommand(filemenu, text, miniquiticon, getApp(), XFileWrite::ID_CLOSEALL);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    // Edit Menu entries
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "undo", "Ctrl-Z");
    text = _("&Undo") + TABS(key) + _("Undo last change.") + PARS(key);
    mc = new FXMenuCommand(editmenu, text, miniundoicon, this, ID_UNDO_FIRST + FXUndoList::ID_UNDO);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "redo", "Ctrl-Y");
    text = _("&Redo") + TABS(key) + _("Redo last undo.") + PARS(key);
    mc = new FXMenuCommand(editmenu, text, miniredoicon, this, ID_UNDO_FIRST + FXUndoList::ID_REDO);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    new FXMenuCommand(editmenu, _("Revert to &saved") + TAB2 + _("Revert to saved document."),
                      minireverticon, this, ID_UNDO_FIRST + FXUndoList::ID_REVERT);

    new FXMenuSeparator(editmenu);
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "copy", "Ctrl-C");
    text = _("&Copy") + TABS(key) + _("Copy selection to clipboard.") + PARS(key);
    mc = new FXMenuCommand(editmenu, text, minicopyicon, this, ID_EDITOR_FIRST + FXText::ID_COPY_SEL);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "cut", "Ctrl-X");
    text = _("Cu&t") + TABS(key) + _("Cut selection to clipboard.") + PARS(key);
    cutmc = new FXMenuCommand(editmenu, text, minicuticon, this, ID_EDITOR_FIRST + FXText::ID_CUT_SEL);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "paste", "Ctrl-V");
    text = _("&Paste") + TABS(key) + _("Paste from clipboard.") + PARS(key);
    pastemc = new FXMenuCommand(editmenu, text, minipasteicon, this, ID_EDITOR_FIRST + FXText::ID_PASTE_SEL);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    new FXMenuSeparator(editmenu);
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "lower_case", "Ctrl-U");
    text = _("Lo&wercase") + TABS(key) + _("Change to lowercase.") + PARS(key);
    mc = new FXMenuCommand(editmenu, text, minilowercaseicon, this, ID_EDITOR_FIRST + FXText::ID_LOWER_CASE);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "upper_case", "Ctrl-Shift-U");
    text = _("Upp&ercase") + TABS(key) + _("Change to uppercase.") + PARS(key);
    mc = new FXMenuCommand(editmenu, text, miniuppercaseicon, this, ID_EDITOR_FIRST + FXText::ID_UPPER_CASE);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "goto_line", "Ctrl-L");
    text = _("&Goto Line...") + TABS(key) + _("Goto line number.") + PARS(key);
    mc = new FXMenuCommand(editmenu, text, minigotoicon, this, WriteWindow::ID_GOTO_LINE);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    // Right mouse popup
    popupmenu = new FXMenuPane(this);
    new FXMenuCommand(popupmenu, _("&Undo"), miniundoicon, this, ID_UNDO_FIRST + FXUndoList::ID_UNDO);
    new FXMenuCommand(popupmenu, _("&Redo"), miniredoicon, this, ID_UNDO_FIRST + FXUndoList::ID_REDO);
    new FXMenuSeparator(popupmenu);
    new FXMenuCommand(popupmenu, _("&Copy"), minicopyicon, this, ID_EDITOR_FIRST + FXText::ID_COPY_SEL);
    new FXMenuCommand(popupmenu, _("Cu&t"), minicuticon, this, ID_EDITOR_FIRST + FXText::ID_CUT_SEL);
    new FXMenuCommand(popupmenu, _("&Paste"), minipasteicon, this, ID_EDITOR_FIRST + FXText::ID_PASTE_SEL);
    new FXMenuCommand(popupmenu, _("Select &All"), NULL, this, ID_EDITOR_FIRST + FXText::ID_SELECT_ALL);

    // View Menu entries
    new FXMenuCheck(viewmenu, _("&Toolbar") + TAB2 + _("Display toolbar."), toolbar, FXWindow::ID_TOGGLESHOWN);
    new FXMenuCheck(viewmenu, _("&Status Line") + TAB2 + _("Display status line."), this, ID_TOGGLE_STATUS_BAR);

    new FXMenuSeparator(viewmenu);
    mc = new FXMenuCommand(viewmenu, _("Zoom &Out"), minizoomouticon, this, ID_ZOOM_OUT);
    mc->setAccelText("Ctrl-");
    mc = new FXMenuCommand(viewmenu, _("Zoom &In"), minizoominicon, this, ID_ZOOM_IN);
    mc->setAccelText("Ctrl+");
    mc = new FXMenuCommand(viewmenu, _("&Reset Zoom"), minizoom100icon, this, ID_ZOOM_RESET);
    mc->setAccelText("Ctrl-0");

    // Search Menu entries
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "search", "Ctrl-F");
    text = _("&Search...") + TABS(key) + _("Search for a string.") + PARS(key);
    mc = new FXMenuCommand(searchmenu, text, minisearchicon, this, WriteWindow::ID_SEARCH);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "replace", "Ctrl-R");
    text = _("&Replace...") + TABS(key) + _("Search for a string and replace with another.") + PARS(key);
    mc = new FXMenuCommand(searchmenu, text, minireplaceicon, this, WriteWindow::ID_REPLACE);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "search_prev", "Ctrl-Shift-G");
    text = _("Search Sel. &Backward") + TABS(key) + _("Search backward for selected text.") + PARS(key);
    mc = new FXMenuCommand(searchmenu, text, minisearchprevicon, this, WriteWindow::ID_SEARCH_BACK_SEL);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "search_next", "Ctrl-G");
    text = _("Search Sel. &Forward") + TABS(key) + _("Search forward for selected text.") + PARS(key);
    mc = new FXMenuCommand(searchmenu, text, minisearchnexticon, this, WriteWindow::ID_SEARCH_FORW_SEL);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));


    // Preferences menu
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "word_wrap", "Ctrl-K");
    text = _("&Word Wrap") + TABS(key) + _("Toggle word wrap mode.") + PARS(key);
    mc = new FXMenuCheck(prefsmenu, text, this, ID_TOGGLE_WRAP);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    key = getApp()->reg().readStringEntry("KEYBINDINGS", "line_numbers", "Ctrl-T");
    text = _("&Line Numbers") + TABS(key) + _("Toggle line numbers mode.") + PARS(key);
    mc = new FXMenuCheck(prefsmenu, text, this, ID_TOGGLE_LINES_NUM);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    new FXMenuCheck(prefsmenu, _("&Overstrike") + TAB2 + _("Toggle overstrike mode."), this,
                    ID_EDITOR_FIRST + FXText::ID_TOGGLE_OVERSTRIKE);
    new FXMenuSeparator(prefsmenu);
    new FXMenuCommand(prefsmenu, _("&Font...") + TAB2 + _("Change text font."), minifontsicon, this, ID_FONT);
    new FXMenuCommand(prefsmenu, _("&More Preferences...") + TAB2 + _("Change other options."), miniprefsicon, this,
                      ID_PREFERENCES);

    for (FXuint id = ID_TAB_1; id <= ID_TAB_50; ++id)
    {
        new FXMenuRadio(tabsmenu, FXString::null, this, id);
    }

    // Help Menu entries
    key = getApp()->reg().readStringEntry("KEYBINDINGS", "help", "F1");
    text = _("&About X File Write") + TABS(key) + _("About X File Write.") + PARS(key);
    mc = new FXMenuCommand(helpmenu, text, NULL, this, ID_ABOUT, 0);
    hotkey = xf_parseaccel(key);
    getAccelTable()->addAccel(hotkey, mc, FXSEL(SEL_COMMAND, FXMenuCommand::ID_ACCEL));

    // Recent files
    mrufiles.setTarget(this);
    mrufiles.setSelector(ID_OPEN_RECENT);

    smoothscroll = true;
}


// Create and show window
void WriteWindow::create()
{
    loadConfig();

    // Read filter history
    FXString history = getApp()->reg().readStringEntry("HISTORY", "filter", "");
    FXString histent = "";
    FilterNum = 0;
    if (history != "")
    {
        int i;
        for (i = 0; ; i++)
        {
            if (i < FILTER_HIST_SIZE)
            {
                histent = history.section(':', i);
                if (xf_strequal(histent.text(), ""))
                {
                    break;
                }
                xf_strlcpy(FilterHistory[i], histent.text(), sizeof(FilterHistory[i]));
            }
            else
            {
                break;
            }
        }
        FilterNum = i;
    }

    FXMainWindow::create();
    dragshell->create();
    filemenu->create();
    editmenu->create();
    searchmenu->create();
    prefsmenu->create();
    viewmenu->create();
    tabsmenu->create();
    helpmenu->create();
    popupmenu->create();
    if (!urilistType)
    {
        urilistType = getApp()->registerDragType(urilistTypeName);
    }
    show(PLACEMENT_DEFAULT);
    editor->setFocus();


    updateTab(*document);

#ifdef STARTUP_NOTIFICATION
    startup_completed();
#endif
}


// Detach window
void WriteWindow::detach()
{
    FXMainWindow::detach();
    dragshell->detach();
    urilistType = 0;
}


// Clean up
WriteWindow::~WriteWindow()
{
    getApp()->window = NULL;
    delete toolbar;
    delete menubar;
    delete dragshell;
    delete filemenu;
    delete editmenu;
    delete searchmenu;
    delete prefsmenu;
    delete viewmenu;
    delete tabsmenu;
    delete helpmenu;
    delete popupmenu;
    documents.clear();
    delete font;
    delete printdialog;
    delete searchdialog;
    delete replacedialog;
}


WriteWindow::Document::~Document()
{
    undo.clear();
    delete text;
    delete tab;
}


// Copy the editor preferences without changing its document state.
static void copyEditorPreferences(FXText* target, const FXText* source)
{
    target->setFont(source->getFont());
    target->setTextColor(source->getTextColor());
    target->setBackColor(source->getBackColor());
    target->setSelBackColor(source->getSelBackColor());
    target->setSelTextColor(source->getSelTextColor());
    target->setCursorColor(source->getCursorColor());
    target->setHiliteBackColor(source->getHiliteBackColor());
    target->setHiliteTextColor(source->getHiliteTextColor());
    target->setBarColor(source->getBarColor());
    target->setNumberColor(source->getNumberColor());
    target->setWrapColumns(source->getWrapColumns());
    target->setTabColumns(source->getTabColumns());
    target->setHiliteMatchTime(source->getHiliteMatchTime());
    target->setTextStyle((target->getTextStyle() & ~TEXT_WORDWRAP) | (source->getTextStyle() & TEXT_WORDWRAP));
}


void WriteWindow::applyEditorPreferences()
{
    for (const auto& doc : documents)
    {
        if (doc.get() != document)
        {
            copyEditorPreferences(doc->text, editor);
        }
    }
}


void WriteWindow::addDocument(const FXString& name, bool readOnly)
{
    std::unique_ptr<Document> doc(new Document);
    doc->filename = name;
    doc->tab = new DocumentTab(tabbook, this);
    doc->text = new WriteText(tabbook, this, ID_TEXT);
    doc->text->setMarginLeft(10);
    doc->text->setEditable(!readOnly);
    if (editor)
    {
        copyEditorPreferences(doc->text, editor);
    }
    doc->undo.mark();
    updateTab(*doc);
    if (id())
    {
        doc->tab->create();
        doc->text->create();
    }

    documents.push_back(std::move(doc));
    selectDocument(documents.size() - 1);
}


void WriteWindow::selectDocument(int index)
{
    tabbook->setCurrent(index);
    document = documents[index].get();
    editor = document->text;
    if (id() && tabbook->shown())
    {
        // Make the new editor visible before moving keyboard focus into it.
        tabbook->layout();
        editor->setFocus();
    }
    getApp()->refresh();
}


void WriteWindow::removeDocument(int index)
{
    int current = tabbook->getCurrent();
    if (current == index)
    {
        // Point the shared controls at a live document before destroying the editor.
        current = index + 1 < (int)documents.size() ? index + 1 : index - 1;
        selectDocument(current);
    }
    documents.erase(documents.begin() + index);
    selectDocument(current > index ? current - 1 : current);
}


void WriteWindow::updateTab(Document& doc)
{
    FXString label = FXPath::name(doc.filename);
    label.substitute('\n', ' ').substitute('\r', ' ').substitute('\t', ' ');
    if (!doc.undo.marked())
    {
        label += " *";
    }
    if (doc.tab->getText() != label)
    {
        doc.tab->setText(label.substitute("&", "&&"));
    }
    doc.tab->setTipText(doc.filename);
    doc.text->setBarColumns(linesnum ? FXMAX(2, FXStringVal(doc.text->getNumLines()).length()) : 0);
}


WriteWindow::Document& WriteWindow::documentForEditor(FXObject* sender) const
{
    if (sender != editor)
    {
        for (const auto& doc : documents)
        {
            if (doc->text == sender)
            {
                return *doc;
            }
        }
    }
    return *document;
}


FXbool WriteWindow::isModified() const
{
    return !document->undo.marked();
}


// Load file
FXbool WriteWindow::loadFile(const FXString& file)
{
    FXFile textfile(file, FXFile::Reading);
    int size, n, i, j, c;
    char* text;

    // Opened file?
    if (!textfile.isOpen())
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("Unable to open file: %s"), file.text());
        return false;
    }

    // FOX text positions and read lengths are signed ints. Check before narrowing.
    FXlong filesize = textfile.size();
    if (filesize < 0 || filesize > INT_MAX)
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("File is too big: %s"), file.text());
        return false;
    }
    size = (int)filesize;

    // Make buffer to load file
    if (!FXMALLOC(&text, char, (size_t)size + 1))
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("File is too big: %s (%d bytes)"), file.text(),
                          size);
        return false;
    }

    // Set wait cursor
    getApp()->beginWaitCursor();

    // Read the file
    n = textfile.readBlock(text, size);
    if (n < 0)
    {
        FXFREE(&text);
        MessageBox::error(this, BOX_OK, _("Error Loading File"), _("Unable to read file: %s"), file.text());
        getApp()->endWaitCursor();
        return false;
    }

    // Strip carriage returns
    if (stripcr)
    {
        for (i = j = 0; j < n; j++)
        {
            c = text[j];
            if (c != '\r')
            {
                text[i++] = c;
            }
        }
        n = i;
    }

    // Set text
    editor->setText(text, n);
    document->text->resetLineNumbers();
    FXFREE(&text);

    // Kill wait cursor
    getApp()->endWaitCursor();

    // Closing a file can update its timestamp on remote file systems (sshfs).
    // Capture the timestamp only after the handle has been closed.
    textfile.close();
    mrufiles.appendFile(file);
    document->filetime = FXStat::modified(file);
    document->named = true;
    document->filename = file;

    // Clear undo records
    document->undo.clear();

    // Mark undo state as clean (saved)
    document->undo.mark();
    updateTab(*document);

    return true;
}


// Save file
FXbool WriteWindow::saveFile(const FXString& file)
{
    const int existing = findDocument(file);
    if (existing >= 0 && documents[existing].get() != document)
    {
        MessageBox::warning(this, BOX_OK, _("Warning"), _("The file is already open in another tab: %s"), file.text());
        return false;
    }

    // Get current file size
    int size = editor->getLength();

    // Get available space on current file system
    FXlong space = xf_getavailablespace(file);

    // Unknown error
    if (space < 0)
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("Unable to save file: %s"), file.text());
        return false;
    }
    // Not enough space left on file system to save the file
    else if (space < size)
    {
        MessageBox::error(this, BOX_OK, _("Error"),
                          _("Not enough space left on device, unable to save file: %s\n\n\
=> To prevent losing data, you should save this file to another device before exiting!"),
                          file.text());
        return false;
    }

    FXFile textfile(file, FXFile::Writing);
    char* text;

    // Opened file?
    if (!textfile.isOpen())
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("Unable to open file: %s"), file.text());
        return false;
    }

    // Alloc buffer
    if (!FXMALLOC(&text, char, (size_t)size + 1))
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("File is too big: %s"), file.text());
        return false;
    }

    // Set wait cursor
    getApp()->beginWaitCursor();

    // Get text from editor
    editor->getText(text, size);

    // Write the file
    int n = textfile.writeBlock(text, size);

    // Ditch buffer
    FXFREE(&text);

    // Kill wait cursor
    getApp()->endWaitCursor();

    // Were we able to write it all?
    if (n != size)
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("File: %s truncated."), file.text());
        return false;
    }

    // Finish remote writes before recording the saved file's timestamp.
    if (!textfile.close())
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("Unable to save file: %s"), file.text());
        return false;
    }
    mrufiles.appendFile(file);
    document->filetime = FXStat::modified(file);
    document->named = true;
    document->filename = file;
    document->undo.mark();
    updateTab(*document);
    return true;
}


// Generate a unique name for an untitled tab.
FXString WriteWindow::unique() const
{
    FXString name = _("untitled");
    for (int suffix = 1; ; ++suffix)
    {
        bool available = true;
        for (const auto& doc : documents)
        {
            if (!doc->named && doc->filename == name)
            {
                available = false;
                break;
            }
        }
        if (available)
        {
            return name;
        }
        name.format(_("untitled%d"), suffix);
    }
}


int WriteWindow::findDocument(const FXString& file) const
{
    struct stat requestedInfo;
    const bool exists = xf_stat(file.text(), &requestedInfo) == 0;
    for (size_t i = 0; i < documents.size(); ++i)
    {
        const Document& doc = *documents[i];
        if (doc.named)
        {
            struct stat openInfo;
            if (doc.filename == file ||
                (exists && xf_stat(doc.filename.text(), &openInfo) == 0 &&
                 requestedInfo.st_dev == openInfo.st_dev && requestedInfo.st_ino == openInfo.st_ino))
            {
                return i;
            }
        }
    }
    return -1;
}


FXbool WriteWindow::openDocument(const FXString& file, bool readOnly)
{
    if (file.empty())
    {
        return false;
    }

    const FXString path = FXPath::absolute(file);
    const int existing = findDocument(path);
    if (existing >= 0)
    {
        selectDocument(existing);
        checkFileChanged();
        return true;
    }

    // Reuse the initial blank tab. Keep other untitled documents as the user left them.
    if (documents.size() == 1 && !document->named && !isModified() && editor->getLength() == 0)
    {
        if (loadFile(path))
        {
            editor->setEditable(!readOnly);
            tabbook->show();
            updateStatusBar();
            selectDocument(0);
            return true;
        }
        return false;
    }

    const int previous = tabbook->getCurrent();
    addDocument(unique(), readOnly);
    if (loadFile(path))
    {
        return true;
    }
    removeDocument(tabbook->getCurrent());
    selectDocument(previous);
    return false;
}


long WriteWindow::onEditorCommand(FXObject* sender, FXSelector sel, void* ptr)
{
    if (!tabbook->shown())
    {
        if (FXSELTYPE(sel) == SEL_UPDATE && FXSELID(sel) == ID_EDITOR_FIRST + FXText::ID_CURSOR_COLUMN)
        {
            FXString empty;
            sender->handle(this, FXSEL(SEL_COMMAND, ID_SETSTRINGVALUE), &empty);
            return 1;
        }
        return FXSELTYPE(sel) == SEL_UPDATE ? onUpdDocument(sender, sel, ptr) : 1;
    }
    return editor->handle(sender, FXSEL(FXSELTYPE(sel), FXSELID(sel) - ID_EDITOR_FIRST), ptr);
}


long WriteWindow::onUndoCommand(FXObject* sender, FXSelector sel, void* ptr)
{
    if (!tabbook->shown())
    {
        return FXSELTYPE(sel) == SEL_UPDATE ? onUpdDocument(sender, sel, ptr) : 1;
    }
    const long result = document->undo.handle(sender, FXSEL(FXSELTYPE(sel), FXSELID(sel) - ID_UNDO_FIRST), ptr);
    if (FXSELTYPE(sel) == SEL_COMMAND)
    {
        updateTab(*document);
    }
    return result;
}


// Visit given line
void WriteWindow::visitLine(int line)
{
    int pos = editor->nextLine(0, line - 1);

    editor->setCursorPos(pos);
    editor->setCenterLine(pos);
}


// Read configuration from registry
void WriteWindow::loadConfig()
{
    FXColor textback, textfore, textselback, textselfore, textcursor, texthilitefore, texthiliteback;
    FXColor textbar, textnumber;
    int wrapping, wrapcols, tabcols;
    int hidetoolbar, hilitematchtime;
    FXString fontspec;

    // Text colors
    textback = getApp()->reg().readColorEntry("OPTIONS", "textbackground", editor->getBackColor());
    textfore = getApp()->reg().readColorEntry("OPTIONS", "textforeground", editor->getTextColor());
    textselback = getApp()->reg().readColorEntry("OPTIONS", "textselbackground", editor->getSelBackColor());
    textselfore = getApp()->reg().readColorEntry("OPTIONS", "textselforeground", editor->getSelTextColor());
    textcursor = getApp()->reg().readColorEntry("OPTIONS", "textcursor", editor->getCursorColor());
    texthiliteback = getApp()->reg().readColorEntry("OPTIONS", "texthilitebackground", editor->getHiliteBackColor());
    texthilitefore = getApp()->reg().readColorEntry("OPTIONS", "texthiliteforeground", editor->getHiliteTextColor());
    textbar = getApp()->reg().readColorEntry("OPTIONS", "textnumberbackground", editor->getBarColor());
    textnumber = getApp()->reg().readColorEntry("OPTIONS", "textnumberforeground", editor->getNumberColor());

    // Font
    fontspec = getApp()->reg().readStringEntry("OPTIONS", "textfont", "");
    if (!fontspec.empty())
    {
        font = new FXFont(getApp(), fontspec);
        font->create();
        editor->setFont(font);
    }

    // Read the Xfe registry
    FXRegistry* reg_xfe = new FXRegistry(XFEAPPNAME, "");
    reg_xfe->read();

    // Get value of the retain window position flag
    save_win_pos = reg_xfe->readUnsignedEntry("SETTINGS", "save_win_pos", false);

    delete reg_xfe;

    // Get size and position from registry
    ww = getApp()->reg().readUnsignedEntry("OPTIONS", "width", DEFAULT_WINDOW_WIDTH);
    hh = getApp()->reg().readUnsignedEntry("OPTIONS", "height", DEFAULT_WINDOW_HEIGHT);

    // Showing the status line?
    showStatusBar = !getApp()->reg().readIntEntry("OPTIONS", "hidestatus", false);

    // Showing the tool bar?
    hidetoolbar = getApp()->reg().readIntEntry("OPTIONS", "hidetoolbar", false);

    // Highlight match time
    hilitematchtime = getApp()->reg().readIntEntry("OPTIONS", "hilitematchtime", 3000);

    // Word wrapping
    wrapping = getApp()->reg().readIntEntry("OPTIONS", "wordwrap", 0);
    wrapcols = getApp()->reg().readIntEntry("OPTIONS", "wrapcols", 80);

    // Tab settings
    tabcols = getApp()->reg().readIntEntry("OPTIONS", "tabcols", 8);

    // Various flags
    stripcr = getApp()->reg().readIntEntry("OPTIONS", "stripreturn", false);
    linesnum = getApp()->reg().readIntEntry("OPTIONS", "linesnum", false);

    // Change the colors
    editor->setTextColor(textfore);
    editor->setBackColor(textback);
    editor->setSelBackColor(textselback);
    editor->setSelTextColor(textselfore);
    editor->setCursorColor(textcursor);
    editor->setHiliteBackColor(texthiliteback);
    editor->setHiliteTextColor(texthilitefore);
    editor->setBarColor(textbar);
    editor->setNumberColor(textnumber);


    updateStatusBar();

    // Hide toolbar
    if (hidetoolbar)
    {
        toolbar->hide();
    }

    // Wrap mode
    if (wrapping)
    {
        editor->setTextStyle(editor->getTextStyle() | TEXT_WORDWRAP);
    }
    else
    {
        editor->setTextStyle(editor->getTextStyle() & ~TEXT_WORDWRAP);
    }

    // Wrap and tab columns
    editor->setWrapColumns(wrapcols);
    editor->setTabColumns(tabcols);

    // Highlight match time
    editor->setHiliteMatchTime(hilitematchtime);

    // Get position and position window
    if (save_win_pos)
    {
        int xpos = getApp()->reg().readIntEntry("OPTIONS", "xpos", DEFAULT_WINDOW_XPOS);
        int ypos = getApp()->reg().readIntEntry("OPTIONS", "ypos", DEFAULT_WINDOW_YPOS);
        position(xpos, ypos, ww, hh);
    }
    else
    {
        position(getX(), getY(), ww, hh);
    }
}


// Save configuration to registry
void WriteWindow::saveConfig()
{
    FXString fontspec;

    // Colors of text
    getApp()->reg().writeColorEntry("OPTIONS", "textbackground", editor->getBackColor());
    getApp()->reg().writeColorEntry("OPTIONS", "textforeground", editor->getTextColor());
    getApp()->reg().writeColorEntry("OPTIONS", "textselbackground", editor->getSelBackColor());
    getApp()->reg().writeColorEntry("OPTIONS", "textselforeground", editor->getSelTextColor());
    getApp()->reg().writeColorEntry("OPTIONS", "textcursor", editor->getCursorColor());
    getApp()->reg().writeColorEntry("OPTIONS", "texthilitebackground", editor->getHiliteBackColor());
    getApp()->reg().writeColorEntry("OPTIONS", "texthiliteforeground", editor->getHiliteTextColor());
    getApp()->reg().writeColorEntry("OPTIONS", "textnumberbackground", editor->getBarColor());
    getApp()->reg().writeColorEntry("OPTIONS", "textnumberforeground", editor->getNumberColor());


    // Write new window size back to registry
    getApp()->reg().writeUnsignedEntry("OPTIONS", "width", getWidth());
    getApp()->reg().writeUnsignedEntry("OPTIONS", "height", getHeight());
    if (save_win_pos)
    {
        getApp()->reg().writeIntEntry("OPTIONS", "xpos", getX());
        getApp()->reg().writeIntEntry("OPTIONS", "ypos", getY());
    }

    // Was status line shown
    getApp()->reg().writeIntEntry("OPTIONS", "hidestatus", !showStatusBar);

    // Was toolbar shown
    getApp()->reg().writeIntEntry("OPTIONS", "hidetoolbar", !toolbar->shown());

    // Highlight match time
    getApp()->reg().writeIntEntry("OPTIONS", "hilitematchtime", editor->getHiliteMatchTime());

    // Wrap mode
    getApp()->reg().writeIntEntry("OPTIONS", "wordwrap", (editor->getTextStyle() & TEXT_WORDWRAP) != 0);
    getApp()->reg().writeIntEntry("OPTIONS", "wrapcols", editor->getWrapColumns());

    // Tab settings
    getApp()->reg().writeIntEntry("OPTIONS", "tabcols", editor->getTabColumns());

    // Strip returns
    getApp()->reg().writeIntEntry("OPTIONS", "stripreturn", stripcr);
    getApp()->reg().writeIntEntry("OPTIONS", "linesnum", linesnum);

    // Search path
    getApp()->reg().writeStringEntry("OPTIONS", "searchpath", searchpath.text());

    // Font
    fontspec = baseTextFont()->getFont();
    getApp()->reg().writeStringEntry("OPTIONS", "textfont", fontspec.text());

    // Filter history
    FXString history = "";
    for (int i = 0; i < FilterNum; i++)
    {
        history += FilterHistory[i];
        history += ":";
    }
    if (FilterNum)
    {
        getApp()->reg().writeStringEntry("HISTORY", "filter", history.text());
    }

    // Write registry options
    getApp()->reg().write();
}


// Harvest the zombies
long WriteWindow::onSigHarvest(FXObject*, FXSelector, void*)
{
    while (waitpid(-1, NULL, WNOHANG) > 0)
    {
    }
    return 1;
}


// About box
long WriteWindow::onCmdAbout(FXObject*, FXSelector, void*)
{
    FXString msg;

    msg.format(_("X File Write Version %s is a simple text editor.\n\n"), VERSION);
    msg += COPYRIGHT;
    MessageBox about(this, _("About X File Write"), msg.text(), xfwicon, BOX_OK | DECOR_TITLE | DECOR_BORDER,
                     JUSTIFY_CENTER_X | ICON_BEFORE_TEXT | LAYOUT_CENTER_Y | LAYOUT_LEFT | LAYOUT_FILL_X |
                     LAYOUT_FILL_Y);
    about.execute(PLACEMENT_OWNER);
    return 1;
}


// Show preferences dialog
long WriteWindow::onCmdMorePrefs(FXObject*, FXSelector, void*)
{
    Preferences preferences(this);
    if (preferences.execute(PLACEMENT_OWNER))
    {
        applyEditorPreferences();
        saveConfig();
    }
    return 1;
}


namespace
{
constexpr int MIN_TEXT_ZOOM = 50;
constexpr int MAX_TEXT_ZOOM = 200;
constexpr int TEXT_ZOOM_STEP = 10;
}


FXFont* WriteWindow::baseTextFont() const
{
    return font ? font : getApp()->getNormalFont();
}


void WriteWindow::applyTextFont()
{
    FXFont* base = baseTextFont();
    std::unique_ptr<FXFont> scaled;
    if (textZoom != 100)
    {
        FXFontDesc desc;
        base->getFontDesc(desc);
        desc.size = FXMAX(1, (desc.size * textZoom + 50) / 100);
        scaled.reset(new FXFont(getApp(), desc));
        scaled->create();
    }

    for (const auto& doc : documents)
    {
        const FXint top = doc->text->getTopLine();
        doc->text->setFont(scaled ? scaled.get() : base);
        doc->text->setTopLine(top);
    }
    zoomFont = std::move(scaled);
}


long WriteWindow::onCmdZoom(FXObject*, FXSelector sel, void*)
{
    if (!tabbook->shown())
    {
        return 0;
    }

    int value = 100;
    switch (FXSELID(sel))
    {
    case ID_ZOOM_IN:
        value = FXMIN(MAX_TEXT_ZOOM, textZoom + TEXT_ZOOM_STEP);
        break;
    case ID_ZOOM_OUT:
        value = FXMAX(MIN_TEXT_ZOOM, textZoom - TEXT_ZOOM_STEP);
        break;
    }
    if (value != textZoom)
    {
        textZoom = value;
        applyTextFont();
    }
    editor->setFocus();
    return 1;
}


long WriteWindow::onUpdZoom(FXObject* sender, FXSelector sel, void*)
{
    const FXuint command = FXSELID(sel);
    const bool enabled = tabbook->shown() &&
                         (command == ID_ZOOM_IN ? textZoom < MAX_TEXT_ZOOM :
                          command == ID_ZOOM_OUT ? textZoom > MIN_TEXT_ZOOM : textZoom != 100);
    sender->handle(this, FXSEL(SEL_COMMAND, enabled ? ID_ENABLE : ID_DISABLE), NULL);
    return 1;
}


// Change text font
long WriteWindow::onCmdFont(FXObject*, FXSelector, void*)
{
    FontDialog fontdlg(this, _("Change Font"), DECOR_BORDER | DECOR_TITLE);
    FXFontDesc fontdesc;

    baseTextFont()->getFontDesc(fontdesc);
    fontdlg.setFontSelection(fontdesc);
    if (fontdlg.execute())
    {
        FXFont* oldfont = font;
        fontdlg.getFontSelection(fontdesc);
        font = new FXFont(getApp(), fontdesc);
        font->create();
        applyTextFont();
        delete oldfont;
    }
    saveConfig();
    return 1;
}


// New
long WriteWindow::onCmdNew(FXObject*, FXSelector, void*)
{
    if (!tabbook->shown())
    {
        tabbook->show();
        updateStatusBar();
        selectDocument(0);
    }
    else
    {
        addDocument(unique(), !editor->isEditable());
    }
    return 1;
}


// Open
long WriteWindow::onCmdOpen(FXObject*, FXSelector, void*)
{
    const char* patterns[] =
    {
        _("All Files"), "*",
        _("Text Files"), "*.txt",
        _("C Source Files"), "*.c",
        _("C++ Source Files"), "*.cpp",
        _("C++ Source Files"), "*.cc",
        _("C++ Source Files"), "*.cxx",
        _("C/C++ Header Files"), "*.h",
        _("HTML Files"), "*.html",
        _("HTML Files"), "*.htm",
        _("PHP Files"), "*.php", NULL
    };

    FileDialog opendialog(this, _("Open Document"));

    opendialog.setSelectMode(SELECTFILE_MULTIPLE);
    opendialog.setPatternList(patterns);
    opendialog.setDirectory(FXPath::directory(getFilename()));
    if (opendialog.execute(PLACEMENT_OWNER))
    {
        FXString* files = opendialog.getFilenames();
        const bool readOnly = !editor->isEditable();
        for (FXuint i = 0; files[i] != FXString::null; ++i)
        {
            openDocument(files[i], readOnly);
        }
        delete[] files;
    }

    return 1;
}


// Open recent file
long WriteWindow::onCmdOpenRecent(FXObject*, FXSelector, void* ptr)
{
    openDocument((const char*)ptr, !editor->isEditable());
    return 1;
}


// See if we can get it as a filename
long WriteWindow::onEditDNDDrop(FXObject* sender, FXSelector, void*)
{
    FXuchar* data;
    FXuint len;

    if (static_cast<FXText*>(sender)->getDNDData(FROM_DRAGNDROP, urilistType, data, len))
    {
        FXString urilist((FXchar*)data, len);
        FXFREE(&data);

        const bool readOnly = !editor->isEditable();
        urilist.substitute("\r", "");
        const FXint lines = urilist.contains('\n') + 1;
        for (FXint i = 0; i < lines; ++i)
        {
            FXString uri = urilist.section('\n', i);
            if (uri.left(5) == "file:")
            {
                openDocument(FXURL::decode(FXURL::fileFromURL(uri)), readOnly);
            }
        }
        return 1;
    }
    return 0;
}


// See if a filename is being dragged over the window
long WriteWindow::onEditDNDMotion(FXObject* sender, FXSelector, void*)
{
    FXText* text = static_cast<FXText*>(sender);
    if (text->offeredDNDType(FROM_DRAGNDROP, urilistType))
    {
        text->acceptDrop(DRAG_COPY);
        return 1;
    }
    return 0;
}


// Save changes, prompt for new filename
FXbool WriteWindow::saveChanges()
{
    FXuint answer;
    FXString file;

    if (isModified())
    {
        answer = MessageBox::question(this, BOX_YES_NO_CANCEL, _("Unsaved Document"),
                                      _("Save %s to file?"), FXPath::name(getFilename()).text());
        if (answer == BOX_CLICKED_CANCEL)
        {
            return false;
        }
        if (answer == BOX_CLICKED_YES)
        {
            file = getFilename();
            if (!document->named)
            {
                FileDialog savedialog(this, _("Save Document"));
                savedialog.setSelectMode(SELECTFILE_ANY);
                savedialog.setFilename(file);
                if (!savedialog.execute())
                {
                    return false;
                }
                file = savedialog.getFilename();
                if (xf_existfile(file))
                {
                    if (BOX_CLICKED_NO == MessageBox::question(this, BOX_YES_NO, _("Overwrite Document"),
                                                               _("Overwrite existing document: %s?"), file.text()))
                    {
                        return false;
                    }
                }
            }
            return saveFile(file);
        }
    }
    return true;
}


// Save
long WriteWindow::onCmdSave(FXObject* sender, FXSelector sel, void* ptr)
{
    if (!tabbook->shown())
    {
        return 1;
    }

    if (!document->named)
    {
        return onCmdSaveAs(sender, sel, ptr);
    }
    saveFile(getFilename());
    return 1;
}


// Save Update
long WriteWindow::onUpdSave(FXObject* sender, FXSelector, void*)
{
    sender->handle(this, isModified() ? FXSEL(SEL_COMMAND, ID_ENABLE) : FXSEL(SEL_COMMAND, ID_DISABLE), NULL);
    return 1;
}


void WriteWindow::updateStatusBar()
{
    if (showStatusBar)
    {
        statusbar->show();
    }
    else
    {
        statusbar->hide();
    }

    const bool active = tabbook->shown();
    if (active)
    {
        statusbar->enable();
    }
    else
    {
        statusbar->disable();
    }
    for (FXWindow* child = statusbar->getFirst(); child; child = child->getNext())
    {
        if (active)
        {
            child->enable();
        }
        else
        {
            child->disable();
        }
    }
}


long WriteWindow::onCmdStatusBar(FXObject*, FXSelector, void*)
{
    showStatusBar = !showStatusBar;
    updateStatusBar();
    return 1;
}


long WriteWindow::onUpdStatusBar(FXObject* sender, FXSelector, void*)
{
    sender->handle(this, FXSEL(SEL_COMMAND, statusbar->shown() ? ID_CHECK : ID_UNCHECK), NULL);
    return 1;
}


long WriteWindow::onUpdDocument(FXObject* sender, FXSelector, void*)
{
    sender->handle(this, FXSEL(SEL_COMMAND, tabbook->shown() ? ID_ENABLE : ID_DISABLE), NULL);
    return 1;
}


// Disable menus and buttons when read only
long WriteWindow::onUpdReadOnly(FXObject* sender, FXSelector, void*)
{
    sender->handle(this, editor->isEditable() ? FXSEL(SEL_COMMAND, ID_ENABLE) : FXSEL(SEL_COMMAND, ID_DISABLE), NULL);

    // Disable cut and paste commands
    // (note: it seems that the context menu commands can't be disabled)
    //paste->disable();
    //pastemc->disable();
    //cut->disable();
    //cutmc->disable();

    return 1;
}


// Save As
long WriteWindow::onCmdSaveAs(FXObject*, FXSelector, void*)
{
    if (!tabbook->shown())
    {
        return 1;
    }

    FileDialog savedialog(this, _("Save Document"));
    FXString file = getFilename();

    savedialog.setSelectMode(SELECTFILE_ANY);
    savedialog.setFilename(file);
    if (savedialog.execute())
    {
        file = savedialog.getFilename();
        if (xf_existfile(file))
        {
            if (BOX_CLICKED_NO == MessageBox::question(this, BOX_YES_NO, _("Overwrite Document"),
                                                       _("Overwrite existing document: %s?"), file.text()))
            {
                return 1;
            }
        }
        saveFile(file);
    }

    return 1;
}


// Close the editor after checking every document for unsaved changes.
FXbool WriteWindow::close(FXbool notify)
{
    if (closing)
    {
        return false;
    }

    closing = true;
    const int previous = tabbook->getCurrent();
    for (size_t i = 0; i < documents.size(); ++i)
    {
        if (!documents[i]->undo.marked())
        {
            selectDocument(i);
            if (!saveChanges())
            {
                closing = false;
                return false;
            }
        }
    }

    selectDocument(previous);
    saveConfig();
    closing = false;
    return FXMainWindow::close(notify);
}


long WriteWindow::onCmdCloseTab(FXObject* sender, FXSelector sel, void*)
{
    if (closing || !tabbook->shown())
    {
        return 1;
    }
    const int current = tabbook->getCurrent();
    int index = current;
    if (FXSELID(sel) == ID_CLOSE_TAB)
    {
        index = 0;
        while (index < (int)documents.size() && documents[index]->tab != sender)
        {
            ++index;
        }
        if (index == (int)documents.size())
        {
            return 0;
        }
    }

    if (!documents[index]->undo.marked())
    {
        selectDocument(index);
        const bool confirmed = saveChanges();
        if (index != current)
        {
            selectDocument(current);
        }
        if (!confirmed)
        {
            return 1;
        }
    }

    if (documents.size() == 1)
    {
        // Retain a blank editor for preferences and reuse it on New or Open.
        tabbook->hide();
        updateStatusBar();
        addDocument(_("untitled"), !editor->isEditable());
        removeDocument(0);
        return 1;
    }

    removeDocument(index);
    if (index == current)
    {
        checkFileChanged();
    }
    return 1;
}


long WriteWindow::onCmdSelectTab(FXObject*, FXSelector, void* ptr)
{
    selectDocument((FXival)ptr);
    checkFileChanged();
    return 1;
}


long WriteWindow::onCmdCycleTab(FXObject*, FXSelector sel, void*)
{
    const int count = documents.size();
    const int step = FXSELID(sel) == ID_NEXT_TAB ? 1 : -1;
    selectDocument((tabbook->getCurrent() + step + count) % count);
    checkFileChanged();
    return 1;
}


long WriteWindow::onKeyPress(FXObject* sender, FXSelector sel, void* ptr)
{
    const auto* event = static_cast<const FXEvent*>(ptr);
    const FXuint modifiers = event->state & (CONTROLMASK | ALTMASK | METAMASK);
    if (modifiers == CONTROLMASK)
    {
        switch (event->code)
        {
        case KEY_plus:
        case KEY_equal:
        case KEY_KP_Add:
            return onCmdZoom(sender, FXSEL(SEL_COMMAND, ID_ZOOM_IN), NULL);
        case KEY_minus:
        case KEY_KP_Subtract:
            return onCmdZoom(sender, FXSEL(SEL_COMMAND, ID_ZOOM_OUT), NULL);
        case KEY_0:
        case KEY_KP_0:
            return onCmdZoom(sender, FXSEL(SEL_COMMAND, ID_ZOOM_RESET), NULL);
        }
    }
    return FXMainWindow::onKeyPress(sender, sel, ptr);
}


long WriteWindow::onEditorKeyPress(FXObject* sender, FXSelector, void* ptr)
{
    const FXEvent* event = static_cast<const FXEvent*>(ptr);
    const FXuint modifiers = event->state & (CONTROLMASK | ALTMASK | METAMASK);
    if (modifiers == CONTROLMASK && (event->code == KEY_Tab || event->code == KEY_ISO_Left_Tab))
    {
        const FXuint command = (event->state & SHIFTMASK) ? ID_PREVIOUS_TAB : ID_NEXT_TAB;
        return onCmdCycleTab(sender, FXSEL(SEL_COMMAND, command), NULL);
    }
    return 0;
}


long WriteWindow::onCmdTabMenu(FXObject*, FXSelector sel, void*)
{
    const size_t which = FXSELID(sel) - ID_TAB_1;
    if (which < documents.size())
    {
        selectDocument(which);
        checkFileChanged();
    }
    return 1;
}


long WriteWindow::onUpdTabMenu(FXObject* sender, FXSelector sel, void*)
{
    const size_t which = FXSELID(sel) - ID_TAB_1;
    if (tabbook->shown() && which < documents.size())
    {
        const Document& doc = *documents[which];
        FXString label = doc.filename;
        label.substitute("&", "&&");
        if (!doc.undo.marked())
        {
            label += " *";
        }
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_SETSTRINGVALUE), &label);
        sender->handle(this, FXSEL(SEL_COMMAND, doc.text == editor ? ID_CHECK : ID_UNCHECK), NULL);
        sender->handle(this, FXSEL(SEL_COMMAND, ID_SHOW), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_HIDE), NULL);
    }
    return 1;
}


// Update title from current filename
long WriteWindow::onUpdateTitle(FXObject* sender, FXSelector sel, void* ptr)
{
    FXMainWindow::onUpdate(sender, sel, ptr);
    if (!tabbook->shown())
    {
        setTitle(_("X File Write"));
        return 1;
    }
    FXString title = FXPath::name(getFilename());
    if (isModified())
    {
        title += _(" (changed)");
    }
    FXString directory = FXPath::directory(getFilename());
    if (!directory.empty())
    {
        title += " - " + directory;
    }

    if (!editor->isEditable())
    {
        title += _(" (read only)");
    }

    setTitle(title);
    return 1;
}


// Print the text
long WriteWindow::onCmdPrint(FXObject*, FXSelector, void*)
{
    if (!tabbook->shown())
    {
        return 1;
    }

    // Read the current print command from the registry
    FXString printcommand, command;

    printcommand = getApp()->reg().readStringEntry("OPTIONS", "print_command", "lpr -P printer");

    // Open print dialog filled with the current print command
    int rc = 1;
    if (printdialog == NULL)
    {
        printdialog = new InputDialog(this, printcommand, _("Print command: \n(ex: lpr -P <printer>)"),
                                      _("Print"), "", bigprinticon);
    }
    printdialog->setText(printcommand);
    printdialog->CursorEnd();
    rc = printdialog->execute(PLACEMENT_CURSOR);
    printcommand = printdialog->getText();

    // If cancel was pressed, exit
    if (!rc)
    {
        return 0;
    }

    // Write the new print command to the registry
    getApp()->reg().writeStringEntry("OPTIONS", "print_command", printcommand.text());

    // Perform the print command
    command = "cat " + xf_quote(getFilename()) + " |" + printcommand + " &";
    int ret = system(command.text());
    if (ret < 0)
    {
        MessageBox::error(this, BOX_OK, _("Error"), _("Can't execute command %s"), command.text());
        return 0;
    }

    return 1;
}


// Toggle wrap mode
long WriteWindow::onCmdWrap(FXObject*, FXSelector, void*)
{
    editor->setTextStyle(editor->getTextStyle() ^ TEXT_WORDWRAP);
    applyEditorPreferences();
    return 1;
}


// Update toggle wrap mode
long WriteWindow::onUpdWrap(FXObject* sender, FXSelector, void*)
{
    if (editor->getTextStyle() & TEXT_WORDWRAP)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);
    }
    return 1;
}


// Toggle lines numbering
long WriteWindow::onCmdLinesNum(FXObject*, FXSelector, void*)
{
    linesnum = !linesnum;
    for (const auto& doc : documents)
    {
        updateTab(*doc);
    }

    return 1;
}


// Update toggle line numbers
long WriteWindow::onUpdLinesNum(FXObject* sender, FXSelector, void*)
{
    if (linesnum)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);
    }
    return 1;
}


// Update box for overstrike mode display
long WriteWindow::onUpdOverstrike(FXObject* sender, FXSelector, void*)
{
    if (!tabbook->shown())
    {
        FXString empty;
        sender->handle(this, FXSEL(SEL_COMMAND, ID_SETSTRINGVALUE), &empty);
        return 1;
    }

    if (!editor->isEditable())
    {
        FXString mode(_("READ ONLY"));
        sender->handle(this, FXSEL(SEL_COMMAND, ID_SETSTRINGVALUE), (void*)&mode);
    }
    else
    {
        FXString mode((editor->getTextStyle() & TEXT_OVERSTRIKE) ? _("OVR") : _("INS"));
        sender->handle(this, FXSEL(SEL_COMMAND, ID_SETSTRINGVALUE), (void*)&mode);
    }

    return 1;
}


// Update box for size display
long WriteWindow::onUpdNumRows(FXObject* sender, FXSelector, void*)
{
    if (!tabbook->shown())
    {
        FXString empty;
        sender->handle(this, FXSEL(SEL_COMMAND, ID_SETSTRINGVALUE), &empty);
        return 1;
    }

    FXint size = document->text->getNumLines();

    sender->handle(this, FXSEL(SEL_COMMAND, ID_SETINTVALUE), (void*)&size);
    return 1;
}


long WriteWindow::onCmdCursorLine(FXObject* sender, FXSelector, void*)
{
    if (!tabbook->shown())
    {
        return 1;
    }

    FXint line = 1;
    sender->handle(this, FXSEL(SEL_COMMAND, ID_GETINTVALUE), &line);
    visitLine(FXCLAMP(1, line, document->text->getNumLines()));
    return 1;
}


long WriteWindow::onUpdCursorLine(FXObject* sender, FXSelector, void*)
{
    if (!tabbook->shown())
    {
        FXString empty;
        sender->handle(this, FXSEL(SEL_COMMAND, ID_SETSTRINGVALUE), &empty);
        return 1;
    }

    FXint line = document->text->getCursorLine();
    sender->handle(this, FXSEL(SEL_COMMAND, ID_SETINTVALUE), &line);
    return 1;
}


// Text inserted; callback has [pos nins]
long WriteWindow::onTextInserted(FXObject* sender, FXSelector, void* ptr)
{
    const FXTextChange* change = (const FXTextChange*)ptr;

    Document& doc = documentForEditor(sender);
    doc.text->updateLineNumbers(change->pos, change->ins, change->nins, NULL, 0);
    FXUndoList& undolist = doc.undo;

    // Log undo record
    if (!undolist.busy())
    {
        undolist.add(new FXTextInsert(doc.text, change->pos, change->nins, change->ins));
        if (undolist.size() > MAXUNDOSIZE)
        {
            undolist.trimSize(KEEPUNDOSIZE);
        }
    }
    updateTab(doc);
    return 1;
}


// Text deleted; callback has [pos ndel]
long WriteWindow::onTextDeleted(FXObject* sender, FXSelector, void* ptr)
{
    const FXTextChange* change = (const FXTextChange*)ptr;

    Document& doc = documentForEditor(sender);
    doc.text->updateLineNumbers(change->pos, NULL, 0, change->del, change->ndel);
    FXUndoList& undolist = doc.undo;

    // Log undo record
    if (!undolist.busy())
    {
        undolist.add(new FXTextDelete(doc.text, change->pos, change->ndel, change->del));
        if (undolist.size() > MAXUNDOSIZE)
        {
            undolist.trimSize(KEEPUNDOSIZE);
        }
    }

    updateTab(doc);
    return 1;
}


// Text replaced; callback has [pos ndel nins]
long WriteWindow::onTextReplaced(FXObject* sender, FXSelector, void* ptr)
{
    const FXTextChange* change = (const FXTextChange*)ptr;

    Document& doc = documentForEditor(sender);
    doc.text->updateLineNumbers(change->pos, change->ins, change->nins, change->del, change->ndel);
    FXUndoList& undolist = doc.undo;

    // Log undo record
    if (!undolist.busy())
    {
        undolist.add(new FXTextReplace(doc.text, change->pos, change->ndel, change->nins, change->del, change->ins));
        if (undolist.size() > MAXUNDOSIZE)
        {
            undolist.trimSize(KEEPUNDOSIZE);
        }
    }

    updateTab(doc);
    return 1;
}


// Released right button
long WriteWindow::onTextRightMouse(FXObject*, FXSelector, void* ptr)
{
    FXEvent* event = (FXEvent*)ptr;

    if (!event->moved)
    {
        popupmenu->popup(NULL, event->root_x, event->root_y);
        getApp()->runModalWhileShown(popupmenu);
    }
    return 1;
}


// Check the active document when the editor regains focus or switches tabs.
long WriteWindow::onFocusIn(FXObject* sender, FXSelector sel, void* ptr)
{
    FXMainWindow::onFocusIn(sender, sel, ptr);
    checkFileChanged();
    return 1;
}


void WriteWindow::checkFileChanged()
{
    if (closing || checkingFile || !document || !document->filetime)
    {
        return;
    }

    const FXString file = document->filename;
    FXTime time = FXStat::modified(file);
    if (time && time != document->filetime)
    {
        checkingFile = true;
        document->filetime = time;
        if (BOX_CLICKED_OK == MessageBox::warning(this, BOX_OK_CANCEL, _("File Was Changed"),
                                                  _("%s\nwas changed by another program. Reload this file from disk?"),
                                                  file.text()))
        {
            const int top = editor->getTopLine();
            const int pos = editor->getCursorPos();
            if (loadFile(file))
            {
                editor->setTopLine(top);
                editor->setCursorPos(FXMIN(pos, editor->getLength()));
            }
        }
        checkingFile = false;
    }
}


// Search text
long WriteWindow::onCmdSearch(FXObject*, FXSelector, void*)
{
    if (!tabbook->shown())
    {
        return 1;
    }

    if (searchdialog == NULL)
    {
        searchdialog = new FXSearchDialog(this, _("Search"), bigsearchicon, options | DECOR_CLOSE);
    }
    searchdialog->setSearchMode(SEARCH_IGNORECASE);

    int beg[10];
    int end[10];
    int pos;
    FXuint code;
    FXString searchstring;
    FXuint searchflags;
    do
    {
        code = searchdialog->execute();
        if (code == FXSearchDialog::DONE)
        {
            return 1;
        }
        searchstring = searchdialog->getSearchText();
        searchflags = searchdialog->getSearchMode();
        pos = editor->isPosSelected(editor->getCursorPos()) ? (searchflags & SEARCH_BACKWARD) ?
              editor->getSelStartPos() - 1 : editor->getSelEndPos() : editor->getCursorPos();
        if (editor->findText(searchstring, beg, end, pos, searchflags | SEARCH_WRAP, 10))
        {
            editor->setAnchorPos(beg[0]);
            editor->extendSelection(end[0], SELECT_CHARS, true);
            editor->setCursorPos(end[0], true);
            editor->makePositionVisible(beg[0]);
            editor->makePositionVisible(end[0]);
        }
        else
        {
            getApp()->beep();
        }
    }
    while (code == FXSearchDialog::SEARCH_NEXT);
    return 1;
}


// Replace text; we assume that findText has called squeezegap()!
long WriteWindow::onCmdReplace(FXObject*, FXSelector, void*)
{
    if (!tabbook->shown())
    {
        return 1;
    }

    if (replacedialog == NULL)
    {
        replacedialog = new FXReplaceDialog(this, _("Replace"), bigreplaceicon, options | DECOR_CLOSE);
    }
    replacedialog->setSearchMode(SEARCH_IGNORECASE);

    int beg[10], end[10], fm, to, len, pos;
    FXuint searchflags, code;
    FXString searchstring;
    FXString replacestring;
    FXString replacevalue;

    FXString buffer;

    do
    {
        code = replacedialog->execute();
        if (code == FXReplaceDialog::DONE)
        {
            return 1;
        }
        // Match offsets refer to the current document, including previous replacements.
        editor->getText(buffer);
        int length = buffer.length();
        searchflags = replacedialog->getSearchMode();
        searchstring = replacedialog->getSearchText();
        replacestring = replacedialog->getReplaceText();
        replacevalue = FXString::null;
        fm = -1;
        to = -1;
        if (code == FXReplaceDialog::REPLACE_ALL)
        {
            searchflags &= ~SEARCH_BACKWARD;
            pos = 0;
            while (editor->findText(searchstring, beg, end, pos, searchflags, 10))
            {
                if (0 <= fm)
                {
                    replacevalue.append(&buffer[pos], beg[0] - pos);
                }
                replacevalue.append(FXRex::substitute(buffer.text(), length, beg, end, replacestring, 10));
                if (fm < 0)
                {
                    fm = beg[0];
                }
                to = end[0];
                pos = end[0];
                if (beg[0] == end[0])
                {
                    pos++;
                }
            }
        }
        else
        {
            pos = editor->isPosSelected(editor->getCursorPos()) ? (searchflags & SEARCH_BACKWARD) ?
                  editor->getSelStartPos() - 1 : editor->getSelEndPos() : editor->getCursorPos();
            if (editor->findText(searchstring, beg, end, pos, searchflags | SEARCH_WRAP, 10))
            {
                replacevalue = FXRex::substitute(buffer.text(), length, beg, end, replacestring, 10);
                fm = beg[0];
                to = end[0];
            }
        }
        if (0 <= fm)
        {
            len = replacevalue.length();
            editor->replaceText(fm, to - fm, replacevalue.text(), len, true);
            editor->setCursorPos(fm + len, true);
            editor->makePositionVisible(editor->getCursorPos());
            editor->setModified(true);
        }
        else
        {
            getApp()->beep();
        }
    }
    while (code == FXReplaceDialog::REPLACE_NEXT);

    return 1;
}


// Search for selected text
long WriteWindow::onCmdSearchSel(FXObject*, FXSelector sel, void*)
{
    if (!tabbook->shown())
    {
        return 1;
    }

    FXString string;
    FXuint searchflags;
    FXString searchstring;
    int pos = editor->getCursorPos();
    int beg, end;

    // First, try UTF-8
    if (getDNDData(FROM_SELECTION, utf8Type, string))
    {
        searchstring = string;
    }
    // Next, try UTF-16
    else if (getDNDData(FROM_SELECTION, utf16Type, string))
    {
        FXUTF16LECodec unicode;         // FIXME maybe other endianness for unix
        searchstring = unicode.mb2utf(string);
    }
    // Finally, try good old 8859-1
    else if (getDNDData(FROM_SELECTION, stringType, string))
    {
        FX88591Codec ascii;
        searchstring = ascii.mb2utf(string);
    }
    // No dice!
    else
    {
        goto x;
    }

    // Search direction
    if (FXSELID(sel) == ID_SEARCH_FORW_SEL)
    {
        if (editor->isPosSelected(pos))
        {
            pos = editor->getSelEndPos();
        }
        searchflags = SEARCH_EXACT | SEARCH_FORWARD;
    }
    else
    {
        if (editor->isPosSelected(pos))
        {
            pos = editor->getSelStartPos() - 1;
        }
        searchflags = SEARCH_EXACT | SEARCH_BACKWARD;
    }

    // Perform search
    if (editor->findText(searchstring, &beg, &end, pos, searchflags | SEARCH_WRAP))
    {
        if ((beg != editor->getSelStartPos()) || (end != editor->getSelEndPos()))
        {
            editor->setAnchorPos(beg);
            editor->extendSelection(end, SELECT_CHARS, true);
            editor->setCursorPos(end);
            editor->makePositionVisible(beg);
            editor->makePositionVisible(end);
            return 1;
        }
    }

    // Beep
x:
    getApp()->beep();
    return 1;
}


// Go to line number
long WriteWindow::onCmdGotoLine(FXObject*, FXSelector, void*)
{
    if (!tabbook->shown())
    {
        return 1;
    }

    int row = editor->getCursorRow() + 1;

    if (FXInputDialog::getInteger(row, this, _("Goto Line"), _("&Goto line number:"), biggotoicon, 1, 2147483647))
    {
        update();
        editor->setCursorRow(row - 1, true);
        editor->makePositionVisible(editor->getCursorPos());
    }
    return 1;
}
