#include "ui/Ui.h"
#include <SDL3/SDL.h>
#include <doctest.h>

using namespace cg;

namespace
{
	struct Phone
	{
		SDL_Surface *surface = SDL_CreateSurface(400, 600, SDL_PIXELFORMAT_RGBA32);
		SDL_Renderer *renderer = SDL_CreateSoftwareRenderer(surface);
		Gfx gfx;
		Ui ui{gfx};
		Input in;
		int clicks = 0, menus = 0, drags = 0, fired = 0;
		Phone()
		{
			REQUIRE(renderer);
			REQUIRE(gfx.init(renderer));
			ui.t = Theme::make(true);
			in.touch = true;
			frame();
		}
		void frame()
		{
			ui.begin(in, 400, 600, 1.f / 60);
			const Ui::Hit h = ui.interact(ui.id("row"), {0, 0, 400, 300}, true);
			clicks += h.clicked;
			drags += h.dragStarted;
			if (h.rightClicked)
			{
				++menus;
				ui.openMenu(in.mx, in.my, {{"First", "", [this] { ++fired; }}, {"Second", "", [this] { ++fired; }}});
			}
			ui.end();
			in.pressed[0] = in.released[0] = false;
		}
		void press(float x, float y)
		{
			in.mx = x;
			in.my = y;
			in.down[0] = in.pressed[0] = true;
			frame();
		}
		void release()
		{
			in.down[0] = false;
			in.released[0] = true;
			frame();
		}
		// like the main loop: no frame without an event or a redraw request
		void wait(int frames)
		{
			for (int i = 0; i < frames && ui.wantsRedraw(); ++i)
			{
				frame();
			}
		}
	};
}

TEST_CASE("holding a still finger opens the menu before it is lifted")
{
	Phone p;
	p.press(390, 50);
	p.wait(60);
	CHECK(p.menus == 1);
	CHECK(p.ui.menuOpen());
	p.in.my += 20;
	p.wait(30);
	p.frame();
	p.release();
	CHECK(p.ui.menuOpen());
	CHECK(p.fired == 0);
	CHECK(p.clicks == 0);

	p.press(300, 70);
	p.release();
	CHECK(p.fired == 1);
	CHECK_FALSE(p.ui.menuOpen());
}

TEST_CASE("a tap is a click and a swipe opens no menu")
{
	Phone p;
	p.press(100, 50);
	p.release();
	CHECK(p.clicks == 1);
	p.press(100, 50);
	p.in.my += 40;
	p.wait(60);
	p.release();
	CHECK(p.menus == 0);
	CHECK(p.drags == 0);
}

TEST_CASE("moving the finger after the hold starts a drag")
{
	Phone p;
	p.press(100, 50);
	p.wait(60);
	p.in.my += 40;
	p.frame();
	CHECK(p.drags == 1);
}

TEST_CASE("pulling a list down counts only from its top")
{
	Phone p;
	const Ui::Id list = p.ui.id("list");
	float pulled = 0, released = 0, offset = 0;
	auto step = [&](float y, bool down, bool edge)
	{
		p.in.mx = 100;
		p.in.my = y;
		p.in.down[0] = down;
		p.in.pressed[0] = down && edge;
		p.in.released[0] = !down && edge;
		p.ui.begin(p.in, 400, 600, 1.f / 60);
		offset = p.ui.beginScroll(list, {0, 0, 400, 600}, 2000);
		p.ui.endScroll();
		pulled = p.ui.pulled(list);
		released = p.ui.pullReleased(list);
		p.ui.end();
	};
	step(100, true, true);
	step(105, true, false);
	CHECK(pulled == 0);
	step(250, true, false);
	CHECK(pulled == 150);
	CHECK(offset == 0);
	step(250, false, true);
	CHECK(released == 150);
	CHECK(pulled == 0);
	step(250, false, false);
	CHECK(released == 0);

	p.ui.scrollTo(list, 300, false);
	step(100, true, true);
	step(200, true, false);
	CHECK(offset == 200);
	step(590, true, false);
	CHECK(offset == 0);
	CHECK(pulled == 0);
	step(590, false, true);
	CHECK(released == 0);
}
