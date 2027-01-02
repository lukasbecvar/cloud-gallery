#pragma once

#include "app/App.h"

namespace cg
{
	struct Views
	{
		static void draw(App &app, Ui &ui);
		static void drawToast(App &app, Ui &ui);
		static void spinner(Ui &ui, float cx, float cy, float r, Color c);
		static void shimmer(Ui &ui, const Rect &r, float radius, bool downloading);
		static void defaultThumb(Ui &ui, const Rect &r, bool video);
		static bool restoreOverlay(App &app, Ui &ui, const ImageItem &it, const Rect &r, Ui::Id id, bool compact, bool onImage);
		static std::string images(int n);
		static std::string mediaCounts(int images, int videos);
		static void openImageMenu(App &app, Ui &ui, int index, float x, float y);
		static void openGalleryMenu(App &app, Ui &ui, const std::string &galleryId, float x, float y);
		static double videoProgress(const App &app, const ImageItem &it, const ImageItem::VideoCopy &copy);

		private:
			static void titleBar(App &app, Ui &ui, const Rect &r);
			static void sidebar(App &app, Ui &ui, const Rect &r);
			static void galleryView(App &app, Ui &ui, const Rect &r, bool narrow);
			static void emptyState(App &app, Ui &ui, const Rect &r, bool narrow);
			static float refreshShift(App &app, Ui &ui, Ui::Id scroll);
			static void refreshEffect(App &app, Ui &ui, const Rect &r, Ui::Id scroll);
			static void grid(App &app, Ui &ui, const Rect &r, bool narrow);
			static void list(App &app, Ui &ui, const Rect &r, bool narrow);
			static void tile(App &app, Ui &ui, int index, const Rect &r, bool dragging);
			static std::string statusText(App &app, bool *problem);
			static void statusBar(App &app, Ui &ui, const Rect &r);
			static Rect transfersRect(App &app, Ui &ui);
			static void transfersPopup(App &app, Ui &ui);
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
