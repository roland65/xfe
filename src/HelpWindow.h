#ifndef HELPWINDOW_H
#define HELPWINDOW_H

#include <memory>
#include <vector>

#include <fx.h>

#include "DialogBox.h"

namespace FX
{
class FXPNGImage;
}

class HelpWindow : public DialogBox
{
public:
    HelpWindow(FXApp* app, const FXString& document);
    ~HelpWindow() override;
    long handle(FXObject* sender, FXSelector selector, void* data) override;

private:
    class SelectableText;

    struct Screenshot
    {
        FXImageFrame* frame;
        std::unique_ptr<FXPNGImage> original;
        std::unique_ptr<FXImage> scaled;
    };

    void setZoom(FXint percent);

    static bool isHeadingRule(const FXString& text);
    static FXint headingEnd(const FXString& text, FXint titleEnd);
    void addText(FXComposite* page, const FXString& text, FXFont* font);
    std::unique_ptr<FXPNGImage> loadScreenshot(const FXString& filename);
    void addScreenshot(FXComposite* page, std::unique_ptr<FXPNGImage> screenshot, FXint lineHeight);

    FXScrollWindow* scroll = NULL;
    std::unique_ptr<FXFont> bodyFont;
    std::unique_ptr<FXFont> zoomFont;
    FXint zoom = 100;
    FXHiliteStyle textStyles[2]{};
    std::vector<SelectableText*> textViews;
    std::vector<Screenshot> screenshots;
};

#endif
