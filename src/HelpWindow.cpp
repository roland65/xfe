#include "config.h"
#include "i18n.h"

#include <string.h>
#include <glib.h>

#include "HelpWindow.h"

#include <FXPNGImage.h>
#include <fxkeys.h>

#include "MessageBox.h"
#include "icons.h"
#include "xfedefs.h"
#include "xfeutils.h"


namespace
{
constexpr FXint MIN_HELP_ZOOM = 50;
constexpr FXint MAX_HELP_ZOOM = 200;
constexpr FXint HELP_ZOOM_STEP = 10;
}


class HelpWindow::SelectableText : public FXText
{
public:
    SelectableText(FXComposite* page, FXScrollWindow* scrollWindow) :
        FXText(page, NULL, 0, TEXT_READONLY | LAYOUT_FILL_X | HSCROLLING_OFF | VSCROLLING_OFF,
               0, 0, 0, 0, 0, 0, 0, 0), scroll(scrollWindow)
    {
    }

    void applyFont(FXFont* font)
    {
        setFont(font);
        const FXString text = getText();
        FXint width = 0;
        for (FXint line = 0; line < text.length(); )
        {
            const FXint newline = text.find('\n', line);
            const FXint end = newline < 0 ? text.length() : newline;
            width = FXMAX(width, font->getTextWidth(text.text() + line, end - line));
            line = end + 1;
        }
        const FXint columnWidth = FXMAX(1, font->getFontWidth());
        setVisibleColumns((width + columnWidth - 1) / columnWidth + 1);
    }

    void setLinks(const FXString& text)
    {
        for (FXint start = text.find("http"); start >= 0; start = text.find("http", start + 1))
        {
            const FXint prefix = strncmp(text.text() + start, "https://", 8) == 0 ? 8 :
                                 strncmp(text.text() + start, "http://", 7) == 0 ? 7 : 0;
            if (!prefix)
            {
                continue;
            }

            FXint end = start + prefix;
            while (end < text.length() && !g_ascii_isspace(text[end]) &&
                   text[end] != '<' && text[end] != '>' && text[end] != '"')
            {
                ++end;
            }
            while (end > start + prefix && strchr(".,;:!?)]", text[end - 1]))
            {
                --end;
            }
            if (end > start + prefix)
            {
                links.push_back({start, end, text.mid(start, end - start)});
                changeStyle(start, end - start, 2);
                start = end - 1;
            }
        }
        const FXint addressLength = sizeof(COPYRIGHT_EMAIL) - 1;
        for (FXint start = text.find(COPYRIGHT_EMAIL); start >= 0;
             start = text.find(COPYRIGHT_EMAIL, start + addressLength))
        {
            links.push_back({start, start + addressLength, "mailto:" COPYRIGHT_EMAIL});
            changeStyle(start, addressLength, 2);
        }
    }

    long handle(FXObject* sender, FXSelector selector, void* data) override
    {
        switch (FXSELTYPE(selector))
        {
        case SEL_MOUSEWHEEL:
            return scroll->handle(this, FXSEL(SEL_MOUSEWHEEL, 0), data);
        case SEL_MOTION:
        {
            const auto& event = *static_cast<const FXEvent*>(data);
            const bool hand = !(event.state & LEFTBUTTONMASK) && linkAt(event);
            FXCursor* cursor = getApp()->getDefaultCursor(hand ? DEF_HAND_CURSOR : DEF_TEXT_CURSOR);
            if (getDefaultCursor() != cursor)
            {
                setDefaultCursor(cursor);
            }
            break;
        }
        case SEL_LEFTBUTTONPRESS:
            pressedLink = linkAt(*static_cast<const FXEvent*>(data));
            break;
        case SEL_LEFTBUTTONRELEASE:
        {
            const auto& event = *static_cast<const FXEvent*>(data);
            const Link* link = linkAt(event);
            const bool activate = link && link == pressedLink && !event.moved && event.click_count == 1 &&
                                  !(event.state & SHIFTMASK);
            pressedLink = NULL;
            const long result = FXText::handle(sender, selector, data);
            if (activate)
            {
                MessageBox::openLink(getShell(), link->url);
                return 1;
            }
            return result;
        }
        default:
            break;
        }
        return FXText::handle(sender, selector, data);
    }

private:
    struct Link
    {
        FXint start;
        FXint end;
        FXString url;
    };

    const Link* linkAt(const FXEvent& event) const
    {
        for (const Link& link : links)
        {
            const FXint y = getYOfPos(link.start);
            if (event.win_y >= y && event.win_y < y + getFont()->getFontHeight() &&
                event.win_x >= getXOfPos(link.start) && event.win_x < getXOfPos(link.end))
            {
                return &link;
            }
        }
        return NULL;
    }

    FXScrollWindow* scroll;
    std::vector<Link> links;
    const Link* pressedLink = NULL;
};


// Keep the translated help text as the source for every heading and paragraph.
HelpWindow::HelpWindow(FXApp* app, const FXString& document) :
    DialogBox(app, _("Help"), DECOR_TITLE | DECOR_BORDER | DECOR_STRETCHABLE |
              DECOR_MINIMIZE | DECOR_MAXIMIZE | DECOR_CLOSE, 0, 0,
              FXMIN(900, app->getRootWindow()->getWidth() - 40),
              FXMIN(680, app->getRootWindow()->getHeight() - 80))
{
    setIcon(minihelpicon);
    setBackColor(app->getBaseColor());

    FXHorizontalFrame* buttons = new FXHorizontalFrame(this, LAYOUT_SIDE_BOTTOM | LAYOUT_FILL_X);
    FXButton* close = new FXButton(buttons, _("&Close"), NULL, this, ID_ACCEPT,
                                   BUTTON_INITIAL | BUTTON_DEFAULT | LAYOUT_RIGHT | FRAME_GROOVE,
                                   0, 0, 0, 0, 20, 20, 5, 5);
    const FXString shortcut = app->reg().readStringEntry("KEYBINDINGS", "close", "Ctrl-W");
    getAccelTable()->addAccel(xf_parseaccel(shortcut), this, FXSEL(SEL_COMMAND, ID_ACCEPT));

    FXFont* normal = app->getNormalFont();
    const FXString spec = app->reg().readStringEntry("SETTINGS", "textfont", DEFAULT_TEXT_FONT);
    if (!spec.empty())
    {
        bodyFont.reset(new FXFont(app, spec));
        bodyFont->create();
        normal = bodyFont.get();
    }
    textStyles[0].normalForeColor = app->getForeColor();
    textStyles[0].normalBackColor = app->getBackColor();
    textStyles[0].selectForeColor = app->getSelforeColor();
    textStyles[0].selectBackColor = app->getSelbackColor();
    textStyles[0].style = FXText::STYLE_BOLD;

    textStyles[1] = textStyles[0];
    textStyles[1].normalForeColor = app->getSelbackColor();
    textStyles[1].style = FXText::STYLE_UNDERLINE;

    scroll = new FXScrollWindow(this, LAYOUT_SIDE_TOP | LAYOUT_FILL_X | LAYOUT_FILL_Y);
    scroll->setBackColor(app->getBackColor());
    FXVerticalFrame* page = new FXVerticalFrame(scroll, LAYOUT_FILL_X, 0, 0, 0, 0,
                                                8, 8, 8, 8, 0, 0);
    page->setBackColor(app->getBackColor());

    // Use the heading order to place screenshots in translated help.
    FXint start = 0;
    FXint headings = 0;
    for (FXint line = 0; line < document.length(); )
    {
        const FXint end = document.find('\n', line);
        if (end < 0)
        {
            break;
        }
        if (headingEnd(document, end) >= 0)
        {
            ++headings;
            const char* image = headings == 2 ? "main-window.png" :
                                headings == 6 ? "preferences.png" :
                                headings == 9 ? "places.png" :
                                headings == 13 ? "rename.png" :
                                headings == 16 ? "network.png" : NULL;
            if (auto screenshot = image ? loadScreenshot(image) : nullptr)
            {
                addText(page, document.mid(start, line - start).trimEnd(), normal);
                addScreenshot(page, std::move(screenshot), normal->getFontHeight());
                start = line;
            }
        }
        line = end + 1;
    }
    addText(page, document.mid(start, document.length() - start), normal);
    if (headings < 2)
    {
        if (auto screenshot = loadScreenshot("main-window.png"))
        {
            addScreenshot(page, std::move(screenshot), normal->getFontHeight());
        }
    }
    close->setFocus();
}


HelpWindow::~HelpWindow()
{
    delete scroll;
}


long HelpWindow::handle(FXObject* sender, FXSelector selector, void* data)
{
    if (FXSELTYPE(selector) == SEL_MOUSEWHEEL)
    {
        const auto& event = *static_cast<const FXEvent*>(data);
        if ((event.state & (CONTROLMASK | ALTMASK | METAMASK)) == CONTROLMASK && event.code)
        {
            // FOX combines consecutive wheel notches into one event.
            const FXint steps = FXMAX(1, FXABS(event.code) / 120);
            setZoom(zoom + (event.code > 0 ? steps : -steps) * HELP_ZOOM_STEP);
            return 1;
        }
    }
    if (FXSELTYPE(selector) == SEL_KEYPRESS)
    {
        const auto& event = *static_cast<const FXEvent*>(data);
        if ((event.state & (CONTROLMASK | ALTMASK | METAMASK)) == CONTROLMASK)
        {
            switch (event.code)
            {
            case KEY_plus:
            case KEY_equal:
            case KEY_KP_Add:
                setZoom(zoom + HELP_ZOOM_STEP);
                return 1;
            case KEY_minus:
            case KEY_KP_Subtract:
                setZoom(zoom - HELP_ZOOM_STEP);
                return 1;
            case KEY_0:
            case KEY_KP_0:
                setZoom(100);
                return 1;
            }
        }
    }
    return DialogBox::handle(sender, selector, data);
}


void HelpWindow::setZoom(FXint percent)
{
    percent = FXCLAMP(MIN_HELP_ZOOM, percent, MAX_HELP_ZOOM);
    if (percent == zoom)
    {
        return;
    }

    FXint x, y;
    scroll->getPosition(x, y);
    const double ratio = static_cast<double>(percent) / zoom;
    FXFont* font = bodyFont ? bodyFont.get() : getApp()->getNormalFont();
    std::unique_ptr<FXFont> scaledFont;
    if (percent != 100)
    {
        FXFontDesc desc;
        font->getFontDesc(desc);
        desc.size = FXMAX(1, (desc.size * percent + 50) / 100);
        scaledFont.reset(new FXFont(getApp(), desc));
        scaledFont->create();
        font = scaledFont.get();
    }
    for (SelectableText* view : textViews)
    {
        view->applyFont(font);
    }
    zoomFont = std::move(scaledFont);

    for (auto& screenshot : screenshots)
    {
        FXPNGImage* original = screenshot.original.get();
        std::unique_ptr<FXImage> scaled;
        if (percent != 100)
        {
            const FXint width = original->getWidth();
            const FXint height = original->getHeight();
            FXColor* pixels = NULL;
            if (FXMEMDUP(&pixels, original->getData(), FXColor, width * height))
            {
                scaled.reset(new FXImage(getApp(), pixels, IMAGE_OWNED, width, height));
                scaled->scale(FXMAX(1, (width * percent + 50) / 100),
                              FXMAX(1, (height * percent + 50) / 100), 1);
                scaled->create();
            }
        }
        screenshot.frame->setImage(scaled ? scaled.get() : original);
        screenshot.scaled = std::move(scaled);
        const FXint padding = 2 * font->getFontHeight();
        screenshot.frame->setPadTop(padding);
        screenshot.frame->setPadBottom(padding);
    }

    zoom = percent;
    scroll->layout();
    scroll->setPosition(static_cast<FXint>(x * ratio), static_cast<FXint>(y * ratio));
}


bool HelpWindow::isHeadingRule(const FXString& text)
{
    if (text.length() < 4 || text[0] != '=')
    {
        return false;
    }
    for (FXint i = 0; i < text.length(); ++i)
    {
        if (text[i] != '=' && text[i] != '-')
        {
            return false;
        }
    }
    return true;
}

FXint HelpWindow::headingEnd(const FXString& text, FXint titleEnd)
{
    const FXint ruleEnd = text.find('\n', titleEnd + 1);
    return (ruleEnd >= 0 && isHeadingRule(text.mid(titleEnd + 1, ruleEnd - titleEnd - 1).trim())) ?
           ruleEnd : -1;
}


void HelpWindow::addText(FXComposite* page, const FXString& text, FXFont* font)
{
    if (text.empty())
    {
        return;
    }

    auto* view = new SelectableText(page, scroll);
    view->setBackColor(page->getBackColor());
    view->setTextColor(getApp()->getForeColor());
    view->setStyled();
    view->setHiliteStyles(textStyles);
    view->setText(text);

    FXint rows = 0;
    for (FXint line = 0; line <= text.length(); )
    {
        const FXint newline = text.find('\n', line);
        ++rows;
        if (newline < 0)
        {
            break;
        }
        const FXint ruleEnd = headingEnd(text, newline);
        if (ruleEnd >= 0)
        {
            view->changeStyle(line, ruleEnd - line, 1);
        }
        line = newline + 1;
    }
    view->setLinks(text);
    view->applyFont(font);
    textViews.push_back(view);
    view->setVisibleRows(rows);
}

std::unique_ptr<FXPNGImage> HelpWindow::loadScreenshot(const FXString& filename)
{
    extern FXString execpath;
    const FXString directory = FXPath::directory(execpath);
    FXFileStream input;
    if (input.open(directory + "/../share/xfe/help/" + filename, FXStreamLoad) ||
        input.open(directory + "/../help/" + filename, FXStreamLoad))
    {
        std::unique_ptr<FXPNGImage> screenshot(new FXPNGImage(getApp(), NULL, IMAGE_KEEP));
        if (screenshot->loadPixels(input) && screenshot->getData())
        {
            return screenshot;
        }
    }
    return nullptr;
}

void HelpWindow::addScreenshot(FXComposite* page, std::unique_ptr<FXPNGImage> screenshot, FXint lineHeight)
{
    const FXint padding = 2 * lineHeight;
    auto* frame = new FXImageFrame(page, screenshot.get(), FRAME_NONE | LAYOUT_CENTER_X,
                                   0, 0, 0, 0, 0, 0, padding, padding);
    frame->setBackColor(page->getBackColor());
    screenshots.push_back({frame, std::move(screenshot), nullptr});
}
