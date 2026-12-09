#pragma once

#include "app/App.h"

namespace cg
{
    struct Views
    {
        static void draw(App &app, Ui &ui);
        static void drawToast(App &app, Ui &ui);
        static void spinner(Ui &ui, float cx, float cy, float r, Color c);
        static std::string images(int n);
        static void openImageMenu(App &app, Ui &ui, int index, float x, float y);
        static void openGalleryMenu(App &app, Ui &ui, const std::string &galleryId, float x, float y);

        private:
            static void titleBar(App &app, Ui &ui, const Rect &r);
            static void sidebar(App &app, Ui &ui, const Rect &r);
            static void galleryView(App &app, Ui &ui, const Rect &r, bool narrow);
            static void emptyState(App &app, Ui &ui, const Rect &r, bool narrow);
            static void grid(App &app, Ui &ui, const Rect &r, bool narrow);
            static void list(App &app, Ui &ui, const Rect &r, bool narrow);
            static void tile(App &app, Ui &ui, int index, const Rect &r, bool dragging);
            static Rect uploadPanelRect(App &app, Ui &ui);
            static void uploadPanel(App &app, Ui &ui);
            static void dropOverlay(App &app, Ui &ui);
    };

    struct ViewerView
    {
        static void draw(App &app, Ui &ui);
    };

    struct DialogViews
    {
        static void draw(App &app, Ui &ui);
    };
}
