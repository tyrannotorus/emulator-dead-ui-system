// SPDX-License-Identifier: MIT
// Copyright 2026 tyrannotorus, from Dead UI System: https://github.com/tyrannotorus/emulator-dead-ui-system
#include "ui.h"
#include "download.h"
#include "recomp.h"

#include <cstdlib>
#include <map>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>

#include <fcntl.h>
#include <strings.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <ft2build.h>
#include FT_FREETYPE_H

// Noto Sans Bold (fonts/NotoSans-Bold.ttf, SIL OFL 1.1: fonts/NotoSans-OFL.txt), in the binary
extern "C" const unsigned char deadui_font[];
extern "C" const unsigned char deadui_font_end[];
__asm__(".section .rodata\n"
		".global deadui_font\n"
		".global deadui_font_end\n"
		".balign 16\n"
		"deadui_font:\n"
		".incbin \"" DEADUI_FONT "\"\n"
		"deadui_font_end:\n"
		".previous\n");

// the small text's characters, drawn once from that font (tools/make-label-cells.sh): for the program's own text, and a
// hosted module's frame counter
extern "C" const unsigned char deadui_label_cells[];
extern "C" const unsigned char deadui_panel_cells[];
extern "C" const unsigned char deadui_counter_cells[];
extern "C" const unsigned char deadui_counter_cells_end[];
__asm__(".section .rodata\n"
		".global deadui_label_cells\n"
		".global deadui_panel_cells\n"
		".global deadui_counter_cells\n"
		".global deadui_counter_cells_end\n"
		".balign 16\n"
		"deadui_label_cells:\n"
		".incbin \"" DEADUI_LABEL_CELLS "\"\n"
		".balign 16\n"
		"deadui_panel_cells:\n"
		".incbin \"" DEADUI_PANEL_CELLS "\"\n"
		".balign 16\n"
		"deadui_counter_cells:\n"
		".incbin \"" DEADUI_COUNTER_CELLS "\"\n"
		"deadui_counter_cells_end:\n"
		".previous\n");

namespace deadui::ui
{
namespace
{

using u64 = std::uint64_t;

// the layout's sizes in pixels, for a screen's size (scale())
struct Layout
{
	float scale = 0;
	int padding = 0;
	int pill = 0;
	int button = 0;
	int buttonMargin = 0;
	int buttonPadding = 0;
	int rowPitch = 0;		// from one row to the next (28 at 1x: its pill a little taller)
	int rowOverhang = 0;	// the pill beyond that, above and below
	int maxRows = 0;		// a page's rows shown at once (arrows: there are more)
	int infoLeading = 0;	// a module's page: from one line of its text to the next
	int infoIndent = 0;		// a list's lines, past the dot
	int infoHeadingGap = 0;	// and under a section's name
	int infoHeight = 0;		// the room for its text, that of the rows
};

Layout layoutOf(int width, int height)
{
	Layout l;
	l.scale = 3.f * std::min((float)width / 1024.f, (float)height / 768.f);
	const auto s = [&l](float v) { return (int)std::lround(v * l.scale); };
	l.padding = s(5);
	l.pill = s(30);
	// the button (20 at 1x) and the rows' pitch from the pill, so that each is centred in it to the pixel
	l.buttonMargin = s(5);
	l.button = l.pill - 2 * l.buttonMargin;
	l.buttonPadding = s(12);
	l.rowOverhang = s(1);
	l.rowPitch = l.pill - 2 * l.rowOverhang;
	// as many rows as fit between the title and the buttons with the Brick's room for the arrows (8 at 1x) above and
	// below them: 6 on the Brick, more on a taller screen
	const int room = height - 2 * (l.padding + l.pill) - 2 * l.rowOverhang - 2 * s(8);
	l.maxRows = std::max(1, room / l.rowPitch);
	l.infoLeading = s(12);
	l.infoIndent = s(8);
	l.infoHeadingGap = s(4);
	l.infoHeight = l.maxRows * l.rowPitch + 2 * l.rowOverhang;
	return l;
}

Layout lay = layoutOf(1024, 768);

// shapes worked out for the layout's sizes, again when they change
struct Shapes
{
	std::optional<Sprite> up, down;		// the arrows
	std::optional<Sprite> download;		// the download icon
};
Shapes shapes;

constexpr int StoreLoadingMs = 400;	// "Loading Store..." up at least this long: never a flash
constexpr int SlideMs = 150;		// a page's rows sliding in, the ones before them out
constexpr float BackdropBrightness = 0.4f;	// the paused game behind the menu (white: 40% grey)

// the palette
constexpr u32 ColorMain = 0xffffff;			// the selected row's pill, the buttons' circles
constexpr u32 ColorAccent = 0x262626;		// the pills behind the title, the hints, the selected option
constexpr u32 ColorAccent2 = 0x999999;		// the buttons' letters
constexpr u32 ColorSelectedText = 0x000000;
constexpr u32 ColorHint = 0xffffff;			// the title, the hints
constexpr u32 ColorBackground = 0x000000;

u64 nowMs()
{
	return (u64)std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
}

// DEADUI_MENUPERF=1 (tests): the menu's pictures, a line a second on stderr: how many, the drawing, the showing (the copy into the
// display and the flip), the longest gap between two, the clock
const bool menuPerf = std::getenv("DEADUI_MENUPERF") != nullptr;
struct MenuPerf
{
	int shows = 0, one = 0, two = 0, more = 0;	// the gaps before them: a refresh, two, longer (nothing moving)
	double draw = 0, show = 0, longest = 0, last = 0, since = 0;
} perf;
double perfNow()
{
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void perfNote(double drawStart, double showStart, double showEnd)
{
	if (perf.since == 0)
		perf.since = showEnd;
	else
	{
		const double gap = showEnd - perf.last;
		perf.longest = std::max(perf.longest, gap);
		(gap <= 18.5 ? perf.one : gap <= 35.0 ? perf.two : perf.more)++;
	}
	perf.last = showEnd, perf.shows++, perf.draw += showStart - drawStart, perf.show += showEnd - showStart;
	if (showEnd - perf.since < 1000)
		return;
	char khz[16] = "?";
	if (FILE *f = std::fopen("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "r"))
	{
		if (!std::fgets(khz, sizeof(khz), f))
			khz[0] = '?', khz[1] = 0;
		std::fclose(f);
		khz[std::strcspn(khz, "\n")] = 0;
	}
	std::fprintf(stderr, DEADUI_APP_NAME " menu: %d pictures in %.0f ms, after a gap of a refresh %d, two %d, longer %d; a picture: drawing %.1f ms, "
			"showing %.1f ms; longest gap %.1f ms; cpu0 %s kHz\n", perf.shows, showEnd - perf.since, perf.one, perf.two, perf.more,
			perf.draw / perf.shows, perf.show / perf.shows, perf.longest, khz);
	perf = MenuPerf {};
	perf.since = perf.last = showEnd;
}

struct LoadedFonts : Fonts
{
	float scale = 0;	// the layout's they are sized for
};
FT_Library fontLibrary;
LoadedFonts *loaded;

// the fonts at the layout's sizes (again when they change)
bool loadFonts()
{
	if (loaded != nullptr && loaded->scale == lay.scale)
		return true;
	if (fontLibrary == nullptr && FT_Init_FreeType(&fontLibrary) != 0)
	{
		fontLibrary = nullptr;
		return false;
	}
	auto f = std::make_unique<LoadedFonts>();
	f->scale = lay.scale;
	const u8 *data = deadui_font;
	const size_t size = (size_t)(deadui_font_end - deadui_font);
	// the start page's (page, pageText): the Brick's 44 and 28 pixels
	if (!f->large.init(fontLibrary, data, size, S(16)) || !f->medium.init(fontLibrary, data, size, S(14))
			|| !f->small.init(fontLibrary, data, size, S(12)) || !f->tiny.init(fontLibrary, data, size, S(10))
			|| !f->page.init(fontLibrary, data, size, S(44 / 3.f)) || !f->pageText.init(fontLibrary, data, size, S(28 / 3.f)))
	{
		std::fprintf(stderr, DEADUI_APP_NAME " menu: the font cannot be read\n");
		return false;
	}
	delete loaded;
	loaded = f.release();
	return true;
}

// the layout for a screen of that size, and the fonts at its sizes
bool fit(int width, int height)
{
	const Layout l = layoutOf(width, height);
	if (l.scale != lay.scale)
		shapes = {};
	lay = l;
	return loadFonts();
}

// a line of a module's page; heading: a section's name, drawn as the store's are; marked: a dot before it, a
// list entry's first line
struct InfoLine
{
	std::string text;
	u32 color = White;
	bool heading = false;
	bool indented = false;
	bool marked = false;
};

struct State
{
	Display *display = nullptr;
	bool open = false;
	Canvas canvas;
	Canvas background;				// the game's frame blurred, behind every page
	std::vector<Screen> screens;	// the pages open, the first at the bottom
	// a page opened (sliding in from the right, the one before out to the left) or left (the other way)
	bool sliding = false;
	bool slideBack = false;
	u64 slideStart = 0;
	std::unique_ptr<Screen> leaving;	// the page left, until it is off the screen
	std::string message;			// shown over everything until A or B
	// a question instead: A does yes (its button saying yesHint), B no
	const char *yesHint = nullptr;
	std::function<void()> yes;
	std::function<void()> no;
	std::function<void()> ok;		// a message only A leaves: what it then does
	bool awaiting = false;			// a Binding row waiting for a control
	std::function<void(const std::string&)> controlAnswer;	// a module's row: what the press does
	// work under way: its page (or text over the page, busyOver) shown, then fn run
	std::function<void()> work;
	std::string workLine;
	std::string workUnder;
	bool workOver = false;
	std::function<void()> hostPage;	// a page of the host's own, over everything (showPage)
	Result result = Result::Open;
	bool dirty = true;
	bool shown = false;			// a picture went to the display since the host last asked (shown())
	Button held = Button::None;		// a direction held: repeated
	u64 repeatAt = 0;
	bool network = false;			// a network connection, again every second while open
	u64 networkAt = 0;
	bool starting = false;			// the start page up
	Host host;						// the main page's
	std::string chosen;				// the core picked in Options: a module's id, empty for the emulator; the
									// game's only once the menu is left
	std::string running;			// the core playing now, the same way
	std::vector<recomp::Module> modules;	// the recomp modules installed for the disc, by title
	std::string discSha1;			// the disc's (its CHD header's)
	// a module being downloaded (its page up until it is done)
	std::thread download;
	std::atomic<uint64_t> downloaded { 0 };
	std::atomic<uint64_t> downloadSize { 0 };
	std::atomic<bool> cancelDownload { false };
	std::atomic<bool> downloadDone { false };
	std::atomic<bool> installing { false };		// fetched and checked: being unpacked
	std::string downloadError;
	recomp::StoreEntry downloading;
	bool updating = false;			// over a version installed
	std::vector<recomp::StoreEntry> store;		// what the Recomp Store's page offers
	std::vector<recomp::StoreEntry> storeCache;	// the list fetched, kept in memory for this run
	bool storeCached = false;
	bool storeAwaitsNetwork = false;	// the store's page, to fetch the list when the network is back
	bool storeFetchFailed = false;		// the last try at the list, said on the store's page
	std::thread storeLoad;			// reading it, its page saying so
	std::atomic<bool> storeLoaded { false };
	std::atomic<bool> cancelStoreLoad { false };
	std::vector<recomp::StoreEntry> storeFetched;
	bool storeFetchedOk = false;
	u64 storeOpenedAt = 0;
	std::vector<InfoLine> info;		// a module's page: its text in lines
	int infoTop = 0;				// the line at the top of it
};
State st;

// GSAP's power1.out: fast, then slowing to a stop
float easeOut(float t)
{
	return 1.f - (1.f - t) * (1.f - t);
}

// a default route outlives a dropped Wi-Fi: its link must be up too
bool linkUp(const char *iface)
{
	char path[96];
	std::snprintf(path, sizeof(path), "/sys/class/net/%s/carrier", iface);
	FILE *f = std::fopen(path, "r");
	if (f == nullptr)
		return false;
	const int carrier = std::fgetc(f);
	std::fclose(f);
	return carrier == '1';
}

bool checkNetwork()
{
	FILE *f = std::fopen("/proc/net/route", "r");
	if (f == nullptr)
		return false;
	bool up = false;
	char line[256];
	// past the header: Iface, Destination, Gateway, Flags, ...
	if (std::fgets(line, sizeof(line), f) != nullptr)
		while (!up && std::fgets(line, sizeof(line), f) != nullptr)
		{
			char iface[32];
			unsigned destination, gateway, flags;
			if (std::sscanf(line, "%31s %x %x %x", iface, &destination, &gateway, &flags) == 4)
				up = destination == 0 && (flags & 1) != 0 && std::strncmp(iface, DEADUI_LINK_PREFIX, std::strlen(DEADUI_LINK_PREFIX)) != 0	// RTF_UP
					&& linkUp(iface);
		}
	std::fclose(f);
	return up;
}

void clearMessage()
{
	st.message.clear();
	st.yesHint = nullptr;
	st.yes = nullptr;
	st.no = nullptr;
	st.ok = nullptr;
}

// a Binding with a control on it (NONE: without, shown empty)
bool bound(const Item& item)
{
	return item.value < (int)item.values.size() && !item.values[item.value].empty() && item.values[item.value] != "NONE";
}

// B leaves the page (its own back if it has one), A does the row's thing, Left/Right picks a Choice's value
void actList(Button code)
{
	Screen& screen = st.screens.back();
	if (code == Button::B || (code == Button::Menu && st.screens.size() == 1))
	{
		if (screen.back)
		{
			const std::function<void()> back = screen.back;
			back();
		}
		else if (st.screens.size() > 1)
			pop();
		return;
	}
	if (screen.act)
	{
		const std::function<void(Button)> act = screen.act;
		act(code);
		return;
	}
	if (screen.items.empty())
		return;
	Item& item = screen.items[screen.selected];
	switch (code)
	{
	case Button::Up:
		move(screen, -1);
		break;
	case Button::Down:
		move(screen, 1);
		break;
	case Button::Left:
	case Button::Right:
	{
		const int step = code == Button::Left ? -1 : 1;
		if (item.row == Row::Choice && !item.values.empty())
		{
			const int count = (int)item.values.size();
			item.value = (item.value + step + count) % count;
			if (item.change)
			{
				// it may change the page's rows, this one's with them
				const std::function<void(int)> change = item.change;
				change(item.value);
			}
		}
		else if (item.shift)
			item.shift(step);
		break;
	}
	case Button::A:
		if (item.row == Row::Binding && item.clear && bound(item))
			item.clear();
		else if (item.confirm)
		{
			// it may change the pages, this one's items with them
			const std::function<void()> confirm = item.confirm;
			confirm();
		}
		break;
	default:
		break;
	}
}

void act(Button code)
{
	if (st.hostPage)
	{
		if (code == Button::A || code == Button::B)
			st.result = Result::Quit;
		return;
	}
	if (st.work || st.screens.empty())
		return;
	st.dirty = true;
	if (!st.message.empty())
	{
		// only A leaves this one
		if (st.ok)
		{
			if (code == Button::A)
			{
				const std::function<void()> ok = st.ok;
				clearMessage();
				ok();
			}
		}
		else if (code == Button::A || code == Button::B)
		{
			const std::function<void()> then = code == Button::A ? st.yes : st.no;
			clearMessage();
			if (then)
				then();
		}
	}
	else
		actList(code);
}

//
// Drawing
//

// a line of text centered in a row, by its capitals' height
int baseline(Font& font, int top, int height)
{
	return top + (height + font.capHeight()) / 2;
}

int buttonWidth(const char *button, const char *hint)
{
	const int w = std::strlen(button) == 1 ? lay.button : lay.button / 2 + loaded->tiny.measure(button);
	return w + lay.buttonMargin + loaded->small.measure(hint);
}

void drawButton(const char *button, const char *hint, int x, int y)
{
	Canvas& c = st.canvas;
	int ox;
	if (std::strlen(button) == 1)
	{
		c.circle(x + lay.button / 2, y + lay.button / 2, lay.button / 2, ColorMain);
		Font& medium = loaded->medium;
		c.text(medium, button, x + (lay.button - medium.measure(button)) / 2, baseline(medium, y, lay.button), ColorAccent2);
		ox = lay.button;
	}
	else
	{
		Font& tiny = loaded->tiny;
		const int w = tiny.measure(button);
		c.pill(x, y, lay.button / 2 + w, lay.button, ColorMain);
		c.text(tiny, button, x + lay.button / 4, baseline(tiny, y, lay.button), ColorAccent2);
		ox = lay.button / 2 + w;
	}
	ox += lay.buttonMargin;
	c.text(loaded->small, hint, x + ox, baseline(loaded->small, y, lay.button), ColorHint);
}

// button and hint pairs in a pill at the bottom right of a page drawn at ox; the pill's width
int drawButtons(const Buttons& pairs, int ox)
{
	if (pairs.empty())
		return 0;
	Canvas& c = st.canvas;
	int ow = lay.buttonMargin;
	for (const auto& pair : pairs)
		ow += buttonWidth(pair.first, pair.second) + lay.buttonMargin;
	int x = ox + c.width() - lay.padding - ow;
	int y = c.height() - lay.padding - lay.pill;
	c.pill(x, y, ow, lay.pill, ColorAccent);
	x += lay.buttonMargin;
	y += lay.buttonMargin;
	for (const auto& pair : pairs)
	{
		drawButton(pair.first, pair.second, x, y);
		x += buttonWidth(pair.first, pair.second) + lay.buttonMargin;
	}
	return ow;
}

// the selected row's description at the bottom left, beside the buttons' pill (width wide), on its line
void drawDescription(const std::string& desc, int width)
{
	if (desc.empty())
		return;
	Canvas& c = st.canvas;
	Font& tiny = loaded->tiny;
	const std::vector<std::string> lines = wrap(tiny, desc, width);
	const int leading = S(12);
	int y = c.height() - lay.padding - (lay.pill + leading * (int)lines.size()) / 2;
	for (const std::string& line : lines)
	{
		c.text(tiny, line, lay.padding, baseline(tiny, y, leading), White);
		y += leading;
	}
}

// where a page's rows start, the same on every page (pages sliding by line up): the most shown, in the middle
// of the room between the title and the buttons
int rowsTop()
{
	return lay.padding + lay.pill + (st.canvas.height() - 2 * (lay.padding + lay.pill) - lay.maxRows * lay.rowPitch) / 2;
}

// gray arrows, 24 x 4 (1x), in the gaps above and below the rows: there is more that way
void drawArrows(int left, bool above, bool below)
{
	const int w = S(24), h = S(4);
	if (!shapes.up)
	{
		const float up[] { 0, (float)h, w / 2.f, 0, (float)w, (float)h };
		const float down[] { 0, 0, (float)w, 0, w / 2.f, (float)h };
		shapes.up.emplace(w, h);
		shapes.up->polygon(up, 3);
		shapes.down.emplace(w, h);
		shapes.down->polygon(down, 3);
	}
	Canvas& c = st.canvas;
	const int top = rowsTop();
	const int x = left + lay.buttonPadding;
	if (above)
		c.sprite(*shapes.up, x, (lay.padding + lay.pill + top - lay.rowOverhang) / 2 - h / 2, Gray);
	if (below)
		c.sprite(*shapes.down, x, (top + lay.maxRows * lay.rowPitch + lay.rowOverhang + c.height() - lay.padding - lay.pill) / 2 - h / 2,
				Gray);
}

// A download icon: an arrow down onto a bar, as high as the font's capitals and about as heavy. Drawn, as Noto
// Sans has no such glyph; x is its left, y the text's baseline.
void drawDownloadIcon(Font& font, int x, int y, u32 color)
{
	if (!shapes.download)
	{
		const float h = (float)font.capHeight();
		const float stem = h * 0.22f, bar = h * 0.18f, gap = h * 0.1f;
		const float tip = h - bar - gap;
		const float shoulder = tip * 0.45f;
		const float middle = h / 2;
		const float arrow[] {
			middle - stem / 2, 0, middle + stem / 2, 0, middle + stem / 2, shoulder,
			h * 0.92f, shoulder, middle, tip, h * 0.08f, shoulder, middle - stem / 2, shoulder
		};
		const float tray[] { 0, h - bar, h, h - bar, h, h, 0, h };
		shapes.download.emplace(font.capHeight(), font.capHeight());
		shapes.download->polygon(arrow, 7);
		shapes.download->polygon(tray, 4);
	}
	st.canvas.sprite(*shapes.download, x, y - font.capHeight(), color);
}

// a page's rows, from the same top on every page (pages sliding by line up), the selected one in a pill, a
// Choice's or Binding's value at the right; arrows above and below when there are more
void drawList(const Screen& screen, int ox)
{
	Canvas& c = st.canvas;
	Font& large = loaded->large;
	const int count = (int)screen.items.size();
	const int shown = std::min(count, lay.maxRows);
	const int top = rowsTop();
	const int overhang = lay.rowOverhang;
	const int left = ox + lay.padding;
	const int right = ox + c.width() - lay.padding;
	for (int i = 0; i < shown; i++)
	{
		const int index = screen.start + i;
		const Item& item = screen.items[index];
		const bool selected = index == screen.selected;
		const int rowTop = top + i * lay.rowPitch;
		if (item.row == Row::Header)
		{
			c.text(loaded->small, item.name, left + lay.buttonPadding, baseline(loaded->small, rowTop, lay.rowPitch), Gray);
			continue;
		}
		std::string value;
		if (item.row == Row::Binding)
			value = selected && st.awaiting ? "..." : bound(item) ? item.values[item.value] : "";
		else if (item.row != Row::Action && item.value < (int)item.values.size())
			value = item.values[item.value];
		// a long value (Core's: a module's title) cut to leave room for the row's name and the arrows
		if (item.row == Row::Choice && !value.empty())
			value = Canvas::fit(large, value, right - left - large.measure(item.name) - large.measure("<    >") - lay.buttonPadding * 4);
		// Left and Right change the selected Choice
		if (selected && item.row == Row::Choice)
			value = "<  " + value + "  >";
		const int valueWidth = value.empty() ? 0 : large.measure(value) + lay.buttonPadding * 2;
		const int iconWidth = item.downloadIcon ? S(5) + large.capHeight() : 0;
		const std::string name = Canvas::fit(large, item.name, right - left - valueWidth - iconWidth - lay.buttonPadding * 2);
		u32 color = enabled(item) ? White : LightGray;
		if (selected)
		{
			if (item.row != Row::Action)
				c.pill(left, rowTop - overhang, right - left, lay.pill, ColorAccent);
			c.pill(left, rowTop - overhang, large.measure(name) + iconWidth + lay.buttonPadding * 2, lay.pill, ColorMain);
			color = ColorSelectedText;
		}
		if (item.downloadIcon)
			drawDownloadIcon(large, left + lay.buttonPadding, baseline(large, rowTop, lay.rowPitch), color);
		c.text(large, name, left + lay.buttonPadding + iconWidth, baseline(large, rowTop, lay.rowPitch), color);
		if (!value.empty())
			c.text(large, value, right - valueWidth + lay.buttonPadding, baseline(large, rowTop, lay.rowPitch),
					enabled(item) ? White : LightGray);
	}
	drawArrows(left, screen.start > 0, screen.start + shown < count);
	if (count > 0 && screen.items[screen.selected].aside)
		screen.items[screen.selected].aside(ox);
}

int infoLineHeight(const InfoLine& line)
{
	return lay.infoLeading + (line.heading ? lay.infoHeadingGap : 0);
}

// the top line that leaves the last line of a module's page at the bottom of its room
int infoLastTop()
{
	int height = 0;
	for (int i = (int)st.info.size() - 1; i >= 0; i--)
	{
		height += infoLineHeight(st.info[i]);
		if (height > lay.infoHeight)
			return i + 1;
	}
	return 0;
}

// a module's page: its text, from the line at the top, in the room of the rows
void drawInfo(int ox)
{
	Font& tiny = loaded->tiny;
	const int left = ox + lay.padding;
	const int x = left + lay.buttonPadding;
	const int bottom = rowsTop() + lay.infoHeight;
	int top = rowsTop();
	int index = st.infoTop;
	for (; index < (int)st.info.size() && top + lay.infoLeading <= bottom; index++)
	{
		const InfoLine& line = st.info[index];
		Font& font = line.heading ? loaded->small : tiny;
		const int y = baseline(font, top, lay.infoLeading);
		if (line.marked)
			st.canvas.text(font, "\xe2\x80\xa2", x, y, line.color);	// a dot
		st.canvas.text(font, line.text, line.indented ? x + lay.infoIndent : x, y, line.color);
		top += infoLineHeight(line);
	}
	drawArrows(left, st.infoTop > 0, index < (int)st.info.size());
}

// a page's rows (or its own body) with their left edge at ox, off the screen while they slide
void drawBody(const Screen& screen, int ox)
{
	if (ox <= -st.canvas.width() || ox >= st.canvas.width())
		return;
	if (screen.body)
		screen.body(ox);
	else
		drawList(screen, ox);
}

// what a page's buttons do: its own, else by its selected row
Buttons pageButtons(const Screen& screen)
{
	if (screen.buttons)
		return screen.buttons();
	Buttons buttons { { "B", "BACK" } };
	if (!screen.items.empty() && screen.items[screen.selected].row == Row::Binding)
	{
		const Item& item = screen.items[screen.selected];
		buttons.push_back({ "A", item.clear && bound(item) ? "CLEAR" : "SET" });
	}
	else if (screen.items.empty() || screen.items[screen.selected].row == Row::Action)
		buttons.push_back({ "A", "OKAY" });
	return buttons;
}

// a page's title in its pill, its buttons, its status or its selected row's description: in place
void drawPills(const Screen& screen)
{
	Canvas& c = st.canvas;
	Font& large = loaded->large;
	const int maxWidth = c.width() - lay.padding * 2;
	const std::string title = Canvas::fit(large, screen.title, maxWidth - lay.buttonPadding * 2);
	c.pill(lay.padding, lay.padding, std::min(maxWidth, large.measure(title) + lay.buttonPadding * 2), lay.pill, ColorAccent);
	c.text(large, title, lay.padding + lay.buttonPadding, baseline(large, lay.padding, lay.pill), ColorHint);
	const int buttonsWidth = drawButtons(pageButtons(screen), 0);
	if (!screen.body || screen.status)
	{
		const std::string desc = screen.status ? screen.status()
				: !screen.items.empty() && !screen.items[screen.selected].desc.empty() ? screen.items[screen.selected].desc
				: screen.desc;
		drawDescription(desc, c.width() - lay.padding * 3 - buttonsWidth);
	}
}

void draw()
{
	const double drawStart = menuPerf ? perfNow() : 0;
	Canvas& c = st.canvas;
	if (st.hostPage)
		st.hostPage();
	else if (st.work && !st.workOver)
		drawPage(st.workLine, st.workUnder);
	else
	{
		c.copy(st.background);
		if (st.work)
			drawMessage(loaded->large, st.workLine, 0, 0, c.width(), c.height());
		else if (!st.message.empty())
		{
			drawMessage(loaded->large, st.message, 0, 0, c.width(), c.height());
			if (st.yes)
				drawButtons({ { "B", "CANCEL" }, { "A", st.yesHint } }, 0);
			else
				drawButtons({ { "A", st.yesHint != nullptr ? st.yesHint : "OKAY" } }, 0);
		}
		else if (!st.screens.empty())
		{
			const Screen& screen = st.screens.back();
			if (st.sliding && (st.slideBack ? st.leaving != nullptr : st.screens.size() > 1))
			{
				// opened: both pages' rows to the left, the new ones in from the right; left: to the right
				const float t = easeOut(std::min(1.f, (float)(nowMs() - st.slideStart) / SlideMs));
				const int shift = (int)std::lround(t * c.width());
				const Screen& from = st.slideBack ? *st.leaving : st.screens[st.screens.size() - 2];
				drawBody(from, st.slideBack ? shift : -shift);
				drawBody(screen, st.slideBack ? shift - c.width() : c.width() - shift);
			}
			else
				drawBody(screen, 0);
			drawPills(screen);
		}
	}
	const double showStart = menuPerf ? perfNow() : 0;
	st.display->show(c.data());
	st.shown = true;
	if (menuPerf)
		perfNote(drawStart, showStart, perfNow());
}

void endStoreLoad()
{
	if (st.storeLoad.joinable())
		st.storeLoad.join();
}

void close(bool resume)
{
	st.cancelStoreLoad = true;
	endStoreLoad();
	st.display->end(resume ? Display::After::LastFrame : Display::After::Stay);
	st.open = false;
	st.screens.clear();
	st.leaving.reset();
	st.sliding = false;
	st.hostPage = nullptr;
	st.work = nullptr;
	clearMessage();
}

// the screen taken for pictures, the canvas and the layout its size
bool begin()
{
	int width, height;
	if (st.display == nullptr || !st.display->begin(width, height))
		return false;
	if (!fit(width, height))
	{
		st.display->end(Display::After::LastFrame);
		return false;
	}
	st.canvas.resize(width, height);
	return true;
}

// a fresh menu: no page, nothing under way
void reset()
{
	st.screens.clear();
	st.leaving.reset();
	st.sliding = false;
	clearMessage();
	st.awaiting = false;
	st.controlAnswer = nullptr;
	st.work = nullptr;
	st.hostPage = nullptr;
	st.result = Result::Open;
	st.dirty = true;
	st.held = Button::None;
	st.chosen = st.running;
	st.network = checkNetwork();
	st.networkAt = nowMs() + 1000;
}

bool moduleInstalled()
{
	return !st.modules.empty();
}

// a module as the player is told of it: its title, or with none declared its name as a
// module. Never the game's title alone, which reads as the game.
std::string moduleName(const std::string& title, const std::string& name)
{
	return title.empty() ? name + " recomp module" : title;
}

void refreshStore(const std::string& name);

// the selected row in view, and a section's name with the section's first row
void reveal(Screen& screen)
{
	int top = screen.selected;
	if (top > 0 && screen.items[top - 1].row == Row::Header)
		top--;
	if (top < screen.start)
		screen.start = top;
	if (screen.selected >= screen.start + lay.maxRows)
		screen.start = screen.selected - lay.maxRows + 1;
}

// the core picked in Options stored as the game's: the module picked, and not the disc's
// others
void keepChosen()
{
	for (const recomp::Module& module : st.modules)
	{
		const std::string core = module.id == st.chosen ? "recomp" : "emulator";
		if (recomp::get("core." + module.id) != core)
			recomp::set("core." + module.id, core);
	}
}

// the module Core is on; none: the emulator
const recomp::Module *chosenModule()
{
	for (const recomp::Module& module : st.modules)
		if (module.id == st.chosen)
			return &module;
	return nullptr;
}

// what a module's control is on now: the pad's inputs, comma separated, or NONE
std::string controlInputs(const recomp::Module& module, const recomp::Control& control)
{
	return recomp::moduleGet(module.id, "control." + control.key, control.def);
}

// kept, and at once in the module it is for, if that one is playing
void keepControl(const recomp::Module& module, const recomp::Control& control, const std::string& inputs)
{
	recomp::moduleSet(module.id, "control." + control.key, inputs);
	if (module.id == st.running && st.host.recompSetting)
		st.host.recompSetting("control." + control.key, inputs);
}

void refreshControls(Screen& screen, const recomp::Module& module)
{
	for (size_t i = 0; i < screen.items.size() && i < module.controls.size(); i++)
	{
		std::string shown = controlInputs(module, module.controls[i]);
		for (size_t comma; (comma = shown.find(',')) != std::string::npos; )
			shown.replace(comma, 1, " / ");
		screen.items[i].values = { shown };
		screen.items[i].value = 0;
	}
}

// a press taken for a control: it leaves any other control that had it, as in the emulator's Controls
void bindControl(const recomp::Module& module, size_t index, const std::string& input)
{
	for (size_t i = 0; i < module.controls.size(); i++)
	{
		if (i == index)
			continue;
		const std::string now = controlInputs(module, module.controls[i]);
		std::string rest;
		bool had = false;
		for (size_t start = 0; start <= now.size(); )
		{
			const size_t comma = std::min(now.find(',', start), now.size());
			const std::string one = now.substr(start, comma - start);
			if (one == input)
				had = true;
			else
				rest += (rest.empty() ? "" : ",") + one;
			start = comma + 1;
		}
		if (had)
			keepControl(module, module.controls[i], rest.empty() ? "NONE" : rest);
	}
	keepControl(module, module.controls[index], input);
	refreshControls(page(), module);
	move(page(), 1);
}

// a module's own controls, as its manifest declares them: nothing here is the emulator's
Screen moduleControlsScreen(const recomp::Module& module)
{
	Screen screen;
	screen.title = "Controls";
	const std::string label = moduleName(module.title, module.name) + " " + module.version;
	screen.status = [label] { return label; };
	for (size_t i = 0; i < module.controls.size(); i++)
	{
		Item item;
		item.name = module.controls[i].name;
		item.row = Row::Binding;
		item.confirm = [module, i] {
			st.controlAnswer = [module, i](const std::string& input) { bindControl(module, i, input); };
			awaitControl(true);
		};
		item.clear = [module, i] {
			keepControl(module, module.controls[i], "NONE");
			refreshControls(page(), module);
		};
		screen.items.push_back(std::move(item));
	}
	refreshControls(screen, module);
	return screen;
}

// Options' rows for a module: its settings as its manifest declares them, kept in its settings.cfg; the module's name and
// version at the bottom left, unless the selected setting says what it does (its manifest's own text for it). Show
// FPS is always the first row, in every module; a module does not declare it. A setting applies at once only in the
// module it is for, if that one is playing. Getting a module, updating it and deleting it are the Recomp Store's.
void addModuleOptions(Screen& screen, const recomp::Module& module)
{
	const bool playing = module.id == st.running;
	screen.desc = moduleName(module.title, module.name) + " " + module.version;
	// the frame rate in the corner, as the emulator's Show FPS
	Item fps;
	fps.name = "Show FPS";
	fps.row = Row::Choice;
	fps.values = { "Off", "On" };
	fps.value = recomp::moduleGet(module.id, "fps", "off") == "on" ? 1 : 0;
	fps.change = [id = module.id, playing](int i) {
		recomp::moduleSet(id, "fps", i ? "on" : "off");
		if (playing && st.host.recompSetting)
			st.host.recompSetting("fps", i ? "on" : "off");
	};
	screen.items.push_back(std::move(fps));
	for (const recomp::Setting& setting : module.settings)
	{
		Item item;
		item.name = setting.name;
		item.desc = setting.desc;
		item.row = Row::Choice;
		const std::string now = recomp::moduleGet(module.id, setting.key, setting.def);
		std::vector<std::string> values;
		for (const auto& value : setting.values)
		{
			if (value.first == now)
				item.value = (int)values.size();
			values.push_back(value.first);
			item.values.push_back(value.second);
		}
		item.change = [id = module.id, key = setting.key, values, playing](int i) {
			recomp::moduleSet(id, key, values[i]);
			if (playing && st.host.recompSetting)
				st.host.recompSetting(key, values[i]);
		};
		screen.items.push_back(std::move(item));
	}
	if (!module.controls.empty())
		screen.items.push_back(entry("Controls", "", [module] { push(moduleControlsScreen(module)); }));
}

// a page of the emulator's settings (Console, Video, Audio), each kept as it changes
Screen settingsScreen(const options::Page& list)
{
	Screen screen;
	screen.title = list.name;
	for (const options::Setting& setting : list.settings)
	{
		Item item;
		item.name = setting.name;
		item.desc = setting.desc;
		item.row = Row::Choice;
		const int now = st.host.emulatorSettings.get(setting);
		for (const auto& choice : setting.choices)
		{
			if (choice.second == now)
				item.value = (int)item.values.size();
			item.values.push_back(choice.first);
		}
		item.change = [s = &setting](int i) { st.host.emulatorSettings.set(*s, s->choices[i].second); };
		screen.items.push_back(std::move(item));
	}
	for (const options::Choice& choice : list.choices)
	{
		Item item;
		item.name = choice.name;
		item.desc = choice.desc;
		item.row = Row::Choice;
		item.values = choice.values();
		item.value = choice.get();
		item.change = choice.set;
		item.available = choice.available;
		screen.items.push_back(std::move(item));
	}
	for (const options::Action& action : list.actions)
	{
		Item item = entry(action.name, action.desc, action.run);
		item.available = action.available;
		screen.items.push_back(std::move(item));
	}
	if (st.host.saveAsDefault)
		screen.items.push_back(saveAsDefaultEntry("Use these settings for every game.", [&list] { st.host.saveAsDefault(list); }));
	return screen;
}

Screen optionsScreen();

// Options' rows for the emulator: its settings, from either core (a module's host keeps them for the emulator's next
// start), then the app's own pages as it gives them
void addEmulatorOptions(Screen& screen)
{
	screen.desc = st.host.version;
	for (const options::Page& list : options::gamePages())
		screen.items.push_back(entry(list.name, list.desc, [&list] { push(settingsScreen(list)); }));
	screen.items.insert(screen.items.end(), st.host.pages.begin(), st.host.pages.end());
}

// what Options shows under Core: the options of the core it is on
void showCoreOptions(Screen& screen)
{
	screen.items.erase(screen.items.begin() + 1, screen.items.end());
	screen.status = nullptr;
	screen.desc.clear();
	if (const recomp::Module *module = chosenModule())
		addModuleOptions(screen, *module);
	else
		addEmulatorOptions(screen);
}

// the game's core, the emulator or a recomp module of it, and under it the options of the core picked
Screen optionsScreen()
{
	Screen screen;
	screen.title = "Options";
	Item core;
	core.name = "Core";
	core.row = Row::Choice;
	core.values = { "Emulator" };
	for (const recomp::Module& module : st.modules)
	{
		if (module.id == st.chosen)
			core.value = (int)core.values.size();
		core.values.push_back(moduleName(module.title, module.name));
	}
	core.available = moduleInstalled;
	// only picked here: leaving this page settles it
	core.change = [](int value) {
		st.chosen = value > 0 ? st.modules[value - 1].id : "";
		showCoreOptions(page());
	};
	screen.items.push_back(std::move(core));
	showCoreOptions(screen);
	screen.back = [] {
		if (st.chosen == st.running)
			pop();
		else
			askCoreRestart();
	};
	return screen;
}

std::string megabytes(uint64_t bytes)
{
	return std::to_string((bytes + (1 << 19)) >> 20) + " MB";
}

// how far the download is, then its unpacking (install()'s bytes of the archive read): what is being
// done, the module, a bar, and under it the megabytes while downloading
void drawDownload(int ox)
{
	Canvas& c = st.canvas;
	const recomp::StoreEntry& e = st.downloading;
	const uint64_t size = st.downloadSize > 0 ? st.downloadSize.load() : e.size;
	const std::string doing = st.installing ? "Installing" : st.cancelDownload ? "Stopping" : "Downloading";
	Font& font = loaded->large;
	Font& small = loaded->small;
	const bool counted = !st.installing;
	const int lines = font.lineHeight() * 2, barHeight = S(6), gap = S(10);
	const int block = lines + gap + barHeight + (counted ? gap / 2 + small.lineHeight() : 0);
	const int top = (c.height() - block) / 2;
	drawMessage(font, doing + "\n" + moduleName(e.title, e.name) + " " + e.version, ox, top, c.width(), lines);
	const int barWidth = c.width() / 2, barX = ox + (c.width() - barWidth) / 2, barY = top + lines + gap;
	const double done = size > 0 ? std::min(1.0, (double)st.downloaded / (double)size) : 0.0;
	c.pill(barX, barY, barWidth, barHeight, ColorAccent);
	if (done > 0)
		c.pill(barX, barY, std::max(barHeight, (int)(barWidth * done)), barHeight, ColorMain);
	if (counted)
		drawMessage(small, megabytes(st.downloaded) + " of " + megabytes(size), ox, barY + barHeight + gap / 2,
				c.width(), small.lineHeight());
}

// the download over (installed, failed or stopped): its page gone, what came of it said; installed, the
// store again, with the module where it now is
void downloadOver()
{
	st.download.join();
	pop();
	if (!st.downloadError.empty())
	{
		message(st.downloadError);
		return;
	}
	st.modules = recomp::installedFor(st.discSha1);
	const std::string name = moduleName(st.downloading.title, st.downloading.name);
	// the module playing now, replaced: the game starts again in it, on A
	if (st.downloading.id == st.running)
	{
		messageThenRestart(name + "\nrequires a restart");
		return;
	}
	pop();
	refreshStore(name);
	message(name + (st.updating ? " is updated." : " is installed."));
}

// fetched (installed by recomp::install) on a thread of its own, its page showing how far; B stops it
void startDownload(const recomp::StoreEntry& entry, bool updating)
{
	st.downloading = entry;
	st.updating = updating;
	st.downloaded = 0;
	st.downloadSize = entry.size;
	st.cancelDownload = false;
	st.downloadDone = false;
	st.installing = false;
	st.downloadError.clear();
	st.download = std::thread([] {
		st.downloadError = recomp::install(st.downloading, st.downloaded, st.downloadSize, st.cancelDownload, st.installing);
		st.downloadDone = true;
	});
	Screen screen;
	screen.title = "Recomp Module";
	screen.body = drawDownload;
	// stopped while it downloads; once unpacking, it finishes
	screen.buttons = [] { return st.installing ? Buttons {} : Buttons { { "B", "STOP" } }; };
	screen.back = [] { st.cancelDownload = true; };
	screen.act = [](Button) {};
	screen.tick = [] {
		if (st.downloadDone)
			downloadOver();
		else
			redraw();
	};
	push(std::move(screen));
}

// whether version a (x.y.z) is newer than b, part by part
bool newer(const std::string& a, const std::string& b)
{
	const char *x = a.c_str(), *y = b.c_str();
	while (*x != '\0' || *y != '\0')
	{
		char *xe, *ye;
		const unsigned long xn = std::strtoul(x, &xe, 10), yn = std::strtoul(y, &ye, 10);
		if (xn != yn)
			return xn > yn;
		x = *xe == '.' ? xe + 1 : xe;
		y = *ye == '.' ? ye + 1 : ye;
		if (x == xe && y == ye)
			break;	// neither moved: not a number there
	}
	return false;
}

void getModule(const recomp::StoreEntry& entry, bool updating)
{
	if (st.network)
		startDownload(entry, updating);
	else
		message("No internet connection.");
}

// a module deleted, and everything of it, its saves too. At once, unless it is the module playing now:
// that one is only marked, and the game starts again emulated; the emulator deletes it as it starts
// (recomp::tidy).
void removeModule(const recomp::Module& module, const std::string& name)
{
	if (module.id == st.running)
	{
		recomp::markForDeletion(module.id);
		st.chosen.clear();
		keepChosen();
		finish(Result::Switch);
		return;
	}
	const bool deleted = recomp::deleteModule(module.id);
	st.modules = recomp::installedFor(st.discSha1);
	pop();
	refreshStore(name);
	message(deleted ? name + " is deleted." : name + "\ncould not be fully deleted.\n" DEADUI_APP_NAME " retries at its next start.");
}

// asked first: it takes the module's saves
void askRemove(const recomp::Module& module, const std::string& name)
{
	std::string question = "Delete\n" + name + " " + module.version + "\nand its saves?";
	if (module.id == st.running)
		question += "\nYour game restarts in the emulator.";
	ask(question, "DELETE", [module, name] { removeModule(module, name); });
}

bool playsThisDisc(const std::vector<std::string>& discs)
{
	return std::find(discs.begin(), discs.end(), st.discSha1) != discs.end();
}

// a module as the store knows it: on offer, installed, or both
struct StoreModule
{
	std::string title;
	bool offered = false;
	recomp::StoreEntry entry;
	bool installed = false;
	recomp::Module own;
	bool usable = true;		// this version of the emulator can run what is on offer
	bool plays = false;		// it plays this game's disc
};

// every module offered and every one installed, offered or not, so that one can always be deleted; by title
std::vector<StoreModule> storeModules()
{
	std::vector<recomp::Module> mine = recomp::allInstalled();
	const std::string appVersion = recomp::get("app.version");
	std::vector<StoreModule> modules;
	for (const recomp::StoreEntry& offer : st.store)
	{
		// what plays on another handheld is not offered here
		if (!recomp::forThisHandheld(offer.platforms))
			continue;
		StoreModule m;
		m.title = moduleName(offer.title, offer.name);
		m.offered = true;
		m.entry = offer;
		m.usable = offer.needs.empty() || !newer(offer.needs, appVersion);
		m.plays = playsThisDisc(offer.discs);
		const auto own = std::find_if(mine.begin(), mine.end(), [&offer](const recomp::Module& module) {
			return module.id == offer.id;
		});
		if (own != mine.end())
		{
			m.installed = true;
			m.own = *own;
			m.plays = m.plays || playsThisDisc(own->discs);
			mine.erase(own);
		}
		modules.push_back(std::move(m));
	}
	for (const recomp::Module& module : mine)
	{
		StoreModule m;
		m.title = moduleName(module.title, module.name);
		m.installed = true;
		m.own = module;
		m.plays = playsThisDisc(module.discs);
		modules.push_back(std::move(m));
	}
	std::stable_sort(modules.begin(), modules.end(), [](const StoreModule& a, const StoreModule& b) {
		return strcasecmp(a.title.c_str(), b.title.c_str()) < 0;
	});
	return modules;
}

bool hasUpdate(const StoreModule& m)
{
	return m.installed && m.offered && m.usable && newer(m.entry.version, m.own.version);
}

// a module's page's text, from its store.json (of the version on offer, unless it is the one installed), in
// sections under their names: Description, Features, Supported Formats, Changelog
// and Source. A section with nothing to say is left out.
std::vector<InfoLine> moduleInfo(const StoreModule& m)
{
	std::string json = m.installed && !hasUpdate(m) ? recomp::readText(m.own.dir + "/store.json") : "";
	if (json.empty())
		json = m.entry.info;
	const recomp::ModuleInfo info = recomp::readInfo(json);
	Font& tiny = loaded->tiny;
	const int width = st.canvas.width() - 2 * (lay.padding + lay.buttonPadding);
	std::vector<InfoLine> lines;
	// a section's name, after a gap
	const auto heading = [&lines](const char *name) {
		if (!lines.empty())
			lines.emplace_back();
		lines.push_back({ name, Gray, true, false, false });
	};
	const auto paragraph = [&](const std::string& text, u32 color) {
		for (const std::string& line : wrap(tiny, text, width))
			lines.push_back({ line, color, false, false, false });
	};
	const auto list = [&](const std::vector<std::string>& entries) {
		for (const std::string& entry : entries)
		{
			bool first = true;
			for (const std::string& line : wrap(tiny, entry, width - lay.infoIndent))
			{
				lines.push_back({ line, White, false, true, first });
				first = false;
			}
		}
	};
	if (!m.installed && !m.usable)
		paragraph("Needs a newer " DEADUI_APP_NAME ".", White);
	if (m.installed && !recomp::forThisHandheld(m.own.platforms))
		paragraph("Not for this handheld.", White);
	if (!info.description.empty())
	{
		heading("Description");
		paragraph(info.description, White);
	}
	if (!info.features.empty())
	{
		heading("Features");
		list(info.features);
	}
	if (!info.formats.empty())
	{
		heading("Supported Formats");
		for (const recomp::ModuleInfo::Format& disc : info.formats)
		{
			paragraph(disc.region + " (" + disc.format + ")", White);
			paragraph(disc.sha1, TextGray);
		}
	}
	heading("Changelog");
	paragraph("Version " + (m.installed && !hasUpdate(m) ? m.own.version : m.entry.version), White);
	list(info.changelog);
	if (!info.repo.empty())
	{
		heading("Source");
		const size_t scheme = info.repo.find("://");
		const std::string link = scheme == std::string::npos ? info.repo : info.repo.substr(scheme + 3);
		// no spaces to break at: after a / or a - instead
		std::string line, piece;
		for (size_t i = 0; i < link.size(); i++)
		{
			piece += link[i];
			if (link[i] != '/' && link[i] != '-' && i + 1 < link.size())
				continue;
			if (!line.empty() && tiny.measure(line + piece) > width)
			{
				lines.push_back({ line, White, false, false, false });
				line.clear();
			}
			line += piece;
			piece.clear();
		}
		if (!line.empty())
			lines.push_back({ line, White, false, false, false });
	}
	return lines;
}

// a module's own page: what it is, and on its buttons what can be done with it as it stands. Up and Down
// scroll the text.
Screen moduleScreen(const StoreModule& m)
{
	st.info = moduleInfo(m);
	st.infoTop = 0;
	const bool update = hasUpdate(m);
	const bool download = !m.installed && m.usable;
	Buttons buttons { { "B", "BACK" } };
	if (m.installed)
		buttons.push_back({ "X", "DELETE" });
	if (update)
		buttons.push_back({ "A", "UPDATE" });
	else if (download)
		buttons.push_back({ "A", "DOWNLOAD" });
	Screen screen;
	screen.title = m.title;
	screen.body = drawInfo;
	screen.buttons = [buttons] { return buttons; };
	screen.act = [m, update, download](Button code) {
		if (code == Button::Up || code == Button::Down)
			st.infoTop = std::max(0, std::min(st.infoTop + (code == Button::Up ? -1 : 1), infoLastTop()));
		else if (code == Button::A && (update || download))
			getModule(m.entry, update);
		else if (code == Button::X && m.installed)
			askRemove(m.own, m.title);
	};
	return screen;
}

Screen currentStore();

// a list that could not be fetched is said, in place of the network's status
std::string storeStatus()
{
	return st.network && st.storeFetchFailed ? "Store could not be loaded" : networkStatus();
}

// the store's page: what is installed, first and with a download icon what has an update, and what can be
// downloaded, each under its section's name unless it has nothing; every module opens its own page. The cursor on this game's
// module if it has one.
Screen storeScreen()
{
	Screen screen;
	screen.title = "Recomp Store";
	screen.status = storeStatus;
	std::vector<StoreModule> modules = storeModules();
	std::stable_partition(modules.begin(), modules.end(), hasUpdate);
	const auto updates = std::count_if(modules.begin(), modules.end(), hasUpdate);
	const char *const sections[] = { "Installed", "Downloadable" };
	for (int section = 0; section < 2; section++)
	{
		bool named = false;
		for (const StoreModule& m : modules)
		{
			if ((m.installed ? 0 : 1) != section)
				continue;
			if (!named)
			{
				Item heading;
				heading.name = sections[section];
				if (section == 0 && updates > 0)
					heading.name += " (" + std::to_string(updates) + (updates == 1 ? " Update" : " Updates") + " Available)";
				heading.row = Row::Header;
				screen.items.push_back(std::move(heading));
				named = true;
			}
			if (m.plays && screen.selected == 0)
				screen.selected = (int)screen.items.size();
			Item row = entry(m.title, "", [m] { push(moduleScreen(m)); });
			row.downloadIcon = hasUpdate(m);
			screen.items.push_back(std::move(row));
		}
	}
	// opened with no network: the list is fetched as soon as there is one, the page then showing it
	st.storeAwaitsNetwork = !st.network;
	screen.tick = [] {
		if (!st.network && !st.storeCached)
			st.storeAwaitsNetwork = true;
		else if (st.network && st.storeAwaitsNetwork)
		{
			st.storeAwaitsNetwork = false;
			page() = currentStore();
			redraw();
		}
	};
	if (screen.items.empty())
	{
		screen.buttons = [] { return Buttons { { "B", "BACK" } }; };
		// nothing to show: says why
		screen.body = [](int ox) {
			const char *why = !st.network ? "No Internet Connection"
					: st.storeFetchFailed ? "Store Could Not Be Loaded" : "No Modules Available";
			drawMessage(loaded->large, why, ox, 0, st.canvas.width(), st.canvas.height());
		};
	}
	else
		reveal(screen);
	return screen;
}

// the store's page again, its rows as they now are: the cursor on the module named, wherever it went, or
// where it was if it has gone
void refreshStore(const std::string& name)
{
	Screen& shown = page();
	Screen fresh = storeScreen();
	const int count = (int)fresh.items.size();
	fresh.selected = std::min(shown.selected, std::max(count - 1, 0));
	for (int i = 0; i < count; i++)
		if (fresh.items[i].row != Row::Header && fresh.items[i].name == name)
			fresh.selected = i;
	fresh.start = std::min(shown.start, std::max(count - lay.maxRows, 0));
	if (count > 0)
		reveal(fresh);
	shown = std::move(fresh);
}

// the page that fetches the list, saying so, its rows then in place of that (B gives up). A list that could not be
// fetched is not kept, so the store tries again when next opened.
Screen loadingStoreScreen()
{
	st.storeLoaded = false;
	st.cancelStoreLoad = false;
	st.storeOpenedAt = nowMs();
	st.storeLoad = std::thread([] {
		st.storeFetchedOk = recomp::storeCatalog(st.storeFetched, st.cancelStoreLoad);
		st.storeLoaded = true;
	});
	Screen screen;
	screen.title = "Recomp Store";
	screen.status = networkStatus;
	screen.body = [](int ox) {
		drawMessage(loaded->large, "Loading Store...", ox, 0, st.canvas.width(), st.canvas.height());
	};
	screen.buttons = [] { return Buttons { { "B", "BACK" } }; };
	screen.act = [](Button) {};
	screen.back = [] {
		st.cancelStoreLoad = true;
		pop();
	};
	screen.tick = [] {
		if (!st.storeLoaded || nowMs() - st.storeOpenedAt < (u64)StoreLoadingMs)
			return;
		endStoreLoad();
		st.store = std::move(st.storeFetched);
		st.storeFetchFailed = !st.storeFetchedOk;
		if (st.storeFetchedOk)
		{
			st.storeCache = st.store;
			st.storeCached = true;
		}
		page() = storeScreen();
		redraw();
	};
	return screen;
}

// The store as things stand. No network comes first: what is installed, to be deleted, whatever was fetched before;
// nothing said of updates or downloads. With one: the list fetched this run, else it is fetched now.
Screen currentStore()
{
	endStoreLoad();
	if (!st.network)
	{
		st.store.clear();
		return storeScreen();
	}
	if (st.storeCached)
	{
		st.store = st.storeCache;
		return storeScreen();
	}
	return loadingStoreScreen();
}

void openStore()
{
	push(currentStore());
}

}	// namespace

void askCoreRestart()
{
	ask("Switching cores requires a restart", "OKAY", [] {
		keepChosen();
		finish(Result::Switch);
	}, [] {
		st.chosen = st.running;
		page() = optionsScreen();
	});
}

Screen mainScreen(const std::string& title, Host host)
{
	Screen screen;
	screen.title = title;
	screen.back = [] { finish(Result::Resume); };
	screen.status = networkStatus;
	screen.items.push_back(entry("Continue", "", [] { finish(Result::Resume); }));
	for (Item *item : { &host.save, &host.load })
	{
		if (item->name.empty())
			item->name = item == &host.save ? "Save" : "Load";
		// the emulator's save states: none in a recomp
		item->available = [] { return st.host.core == Core::Emulator; };
		screen.items.push_back(*item);
	}
	screen.items.push_back(entry("Options", "", [] { push(optionsScreen()); }));
	screen.items.push_back(entry("Recomp Store", "", [store = host.store] {
		if (store)
			store();
		else
			openStore();
	}));
	screen.items.push_back(entry("Quit", "", [] { finish(Result::Quit); }));
	st.discSha1 = recomp::discId(host.disc);
	st.modules = recomp::installedFor(st.discSha1);
	st.running = host.core == Core::Recomp ? recomp::runningModule() : "";
	st.host = std::move(host);
	return screen;
}

void setDisplay(Display *display)
{
	st.display = display;
}

Fonts& fonts()
{
	return *loaded;
}

Canvas& canvas()
{
	return st.canvas;
}

float scale()
{
	return lay.scale;
}

int S(float v)
{
	return (int)std::lround(v * lay.scale);
}

int padding()
{
	return lay.padding;
}

int pillSize()
{
	return lay.pill;
}

int buttonSize()
{
	return lay.button;
}

int buttonMargin()
{
	return lay.buttonMargin;
}

int buttonPadding()
{
	return lay.buttonPadding;
}

Item entry(const std::string& name, const std::string& desc, std::function<void()> confirm)
{
	Item item;
	item.name = name;
	item.desc = desc;
	item.confirm = std::move(confirm);
	return item;
}

Item saveAsDefaultEntry(const std::string& desc, std::function<void()> save)
{
	return entry("Save as default", desc, [save = std::move(save)] {
		message("Saved as default.");
		save();
	});
}

bool enabled(const Item& item)
{
	return item.row != Row::Header && (!item.available || item.available());
}

bool open(const std::vector<u8>& frame, int frameWidth, int frameHeight, Screen first)
{
	if (st.open)
		return true;
	if (!begin())
		return false;
	const int width = st.canvas.width();
	const int height = st.canvas.height();
	// blurred (a spread, the standard deviation, of shrink * sqrt(radius * (radius + 1)): about 13 of the
	// frame's pixels) and darkened, so that white text reads over a white screen too; scaled to the screen
	// once, as every page is drawn over it
	int blurredWidth, blurredHeight;
	const std::vector<u8> blurred = blur(frame, frameWidth, frameHeight, 2, 6, blurredWidth, blurredHeight);
	st.background.resize(width, height);
	st.background.clear(ColorBackground);
	if (!blurred.empty())
		st.background.picture(blurred.data(), blurredWidth, blurredHeight, 0, 0, width, height, BackdropBrightness);
	reset();
	st.screens.push_back(std::move(first));
	st.open = true;
	return true;
}

bool isOpen()
{
	return st.open;
}

bool pageReadsPad()
{
	return st.open && !st.screens.empty() && st.screens.back().readsPad;
}

void push(Screen screen)
{
	st.screens.push_back(std::move(screen));
	st.leaving.reset();
	st.sliding = true;
	st.slideBack = false;
	st.slideStart = nowMs();
	st.dirty = true;
}

void pop()
{
	st.leaving = std::make_unique<Screen>(std::move(st.screens.back()));
	st.screens.pop_back();
	st.sliding = true;
	st.slideBack = true;
	st.slideStart = nowMs();
	st.dirty = true;
}

Screen& page()
{
	return st.screens.back();
}

size_t depth()
{
	return st.screens.size();
}

// to the next row enabled that way (around the end); none: where it is
void move(Screen& screen, int step)
{
	const int count = (int)screen.items.size();
	if (count == 0)
		return;
	for (int i = 1; i <= count; i++)
	{
		const int index = ((screen.selected + step * i) % count + count) % count;
		if (enabled(screen.items[index]))
		{
			screen.selected = index;
			break;
		}
	}
	reveal(screen);
}

void redraw()
{
	st.dirty = true;
}

void message(const std::string& text)
{
	clearMessage();
	st.message = text;
	st.dirty = true;
}

void messageThenRestart(const std::string& text, const char *hint)
{
	message(text);
	st.yesHint = hint;
	st.ok = [] { finish(Result::Switch); };
}

void ask(const std::string& text, const char *yesHint, std::function<void()> yes, std::function<void()> no)
{
	st.message = text;
	st.yesHint = yesHint;
	st.yes = std::move(yes);
	st.no = std::move(no);
	st.dirty = true;
}

void work(const std::string& line, const std::string& under, std::function<void()> fn)
{
	st.work = std::move(fn);
	st.workLine = line;
	st.workUnder = under;
	st.workOver = false;
	st.dirty = true;
}

void busy(const std::string& text, std::function<void()> fn)
{
	work(text, "", std::move(fn));
	st.workOver = true;
}

void awaitControl(bool waiting)
{
	st.awaiting = waiting;
	st.dirty = true;
}

bool awaitingControl()
{
	return st.awaiting;
}

void controlPressed(const std::string& input)
{
	static const std::vector<std::string> inputs { "A", "B", "X", "Y", "L1", "R1", "L2", "R2", "SELECT", "START", "FN1", "FN2",
		"L3", "R3", "UP", "DOWN", "LEFT", "RIGHT" };
	if (!st.controlAnswer || std::find(inputs.begin(), inputs.end(), input) == inputs.end())
		return;
	const std::function<void(const std::string&)> answer = std::move(st.controlAnswer);
	st.controlAnswer = nullptr;
	st.awaiting = false;
	st.dirty = true;
	answer(input);
}

void button(Button code, bool pressed)
{
	if (!st.open)
		return;
	if (!pressed)
	{
		if (code == st.held)
			st.held = Button::None;
		return;
	}
	if (code == Button::Up || code == Button::Down || code == Button::Left || code == Button::Right)
	{
		st.held = code;
		st.repeatAt = nowMs() + 300;
	}
	act(code);
}

void finish(Result result)
{
	st.result = result;
}

bool shown()
{
	const bool was = st.shown;
	st.shown = false;
	return was;
}

Result frame()
{
	if (!st.open)
		return Result::Resume;
	// work once its screen is up
	if (st.work && !st.dirty)
	{
		const std::function<void()> fn = std::move(st.work);
		st.work = nullptr;
		st.dirty = true;
		fn();
	}
	if (!st.screens.empty() && st.screens.back().tick && st.result == Result::Open)
	{
		const std::function<void()> tick = st.screens.back().tick;
		tick();
	}
	const u64 now = nowMs();
	// a page sliding: drawn every frame until it is in place
	if (st.sliding)
	{
		if (now - st.slideStart >= (u64)SlideMs)
		{
			st.sliding = false;
			st.leaving.reset();
		}
		st.dirty = true;
	}
	// the network, for the pages' status
	if (now >= st.networkAt)
	{
		st.networkAt = now + 1000;
		const bool up = checkNetwork();
		if (up != st.network)
		{
			st.network = up;
			st.dirty = true;
		}
	}
	if (st.held != Button::None && st.result == Result::Open && now >= st.repeatAt)
	{
		st.repeatAt = now + 100;
		act(st.held);
	}
	if (st.result == Result::Open && st.dirty)
	{
		// off a row disabled meanwhile (a session's Continue, the other Brick gone), or as a page opens
		if (!st.screens.empty())
		{
			Screen& screen = st.screens.back();
			if (!screen.items.empty() && !enabled(screen.items[screen.selected]))
				move(screen, 1);
		}
		draw();
		st.dirty = false;
	}
	const Result result = st.result;
	if (result == Result::Switch)
	{
		// the start page left up while the game starts again in the other core
		drawPage("Loading...", st.host.disc.substr(st.host.disc.find_last_of('/') + 1));
		st.display->show(st.canvas.data());
	}
	if (result != Result::Open)
		close(result == Result::Resume);
	return result;
}

bool showStart(const std::string& line, const std::string& under, const std::string& note)
{
	if (st.starting)
		return true;
	if (st.open || !begin())
		return false;
	drawPage(line, under, note);
	st.display->show(st.canvas.data());
	st.starting = true;
	return true;
}

bool starting()
{
	return st.starting;
}

void startLine(const std::string& line, const std::string& under)
{
	if (!st.starting)
		return;
	drawPage(line, under);
	st.display->show(st.canvas.data());
}

void endStart()
{
	if (!st.starting)
		return;
	st.display->end(Display::After::NextFrame);
	st.starting = false;
}

namespace
{

constexpr int NoticeFadeMs = 300;

// the canvas faded in from black or out to it over NoticeFadeMs, a picture each 16 ms
void fadeCanvas(bool in)
{
	const Canvas& c = st.canvas;
	const size_t count = (size_t)c.width() * c.height();
	const u32 *from = c.data();
	std::vector<u32> frame(count);
	const u64 start = nowMs();
	while (true)
	{
		const float t = std::min(1.f, (float)(nowMs() - start) / NoticeFadeMs);
		const u32 k = (u32)((in ? t : 1.f - t) * 256.f);
		for (size_t i = 0; i < count; i++)
		{
			const u32 p = from[i];
			frame[i] = (p & 0xff000000) | ((((p & 0xff00ff) * k) >> 8) & 0xff00ff) | ((((p & 0x00ff00) * k) >> 8) & 0x00ff00);
		}
		st.display->show(frame.data());
		if (t >= 1.f)
			return;
		std::this_thread::sleep_for(std::chrono::milliseconds(16));
	}
}

}

bool notice(const std::string& text, const std::function<Button()>& button)
{
	if (!st.starting)
		return false;
	fadeCanvas(false);
	drawPage(text, "");
	drawButtons({ { "A", "OKAY" } }, 0);
	fadeCanvas(true);
	while (button() != Button::A)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	fadeCanvas(false);
	st.canvas.clear(Black);
	st.display->show(st.canvas.data());
	return true;
}

bool showPage(std::function<void()> draw)
{
	if (!st.starting && !begin())
		return false;
	st.starting = false;
	reset();
	st.hostPage = std::move(draw);
	st.open = true;
	return true;
}

void putPage(const std::string& line, const std::string& under)
{
	const int fd = ::open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;
	fb_var_screeninfo var {};
	fb_fix_screeninfo fix {};
	if (ioctl(fd, FBIOGET_VSCREENINFO, &var) == 0 && ioctl(fd, FBIOGET_FSCREENINFO, &fix) == 0
			&& var.bits_per_pixel == 32 && fit((int)var.xres, (int)var.yres))
	{
		st.canvas.resize((int)var.xres, (int)var.yres);
		drawPage(line, under);
		// the canvas is fb0's BGRA already: row by row into the page on show
		for (u32 y = 0; y < var.yres; y++)
			if (pwrite(fd, st.canvas.data() + (size_t)y * var.xres, (size_t)var.xres * 4,
					(off_t)(var.yoffset + y) * fix.line_length + (off_t)var.xoffset * 4) < 0)
				break;
	}
	::close(fd);
}

void drawPage(const std::string& line, const std::string& under, const std::string& note)
{
	Canvas& c = st.canvas;
	Font& big = loaded->page;
	Font& text = loaded->pageText;
	// the Brick's 904 pixels at most, 60 from its sides
	const int width = std::min(c.width() - S(40), S(904 / 3.f));
	const std::vector<std::string> lines = wrap(big, line, width);
	const std::vector<std::string> unders = under.empty() ? std::vector<std::string>() : wrap(text, under, width);
	// the note: broken at '\n', and at spaces where wider than the page
	std::vector<std::string> notes;
	for (size_t from = 0; !note.empty() && from <= note.size();)
	{
		const size_t at = std::min(note.find('\n', from), note.size());
		for (const std::string& l : wrap(big, note.substr(from, at - from), width))
			notes.push_back(l);
		from = at + 1;
	}
	const int gap = unders.empty() ? 0 : S(16 / 3.f);
	const int noteGap = notes.empty() ? 0 : big.lineHeight();
	// all of it centered together
	int y = (c.height() - (int)lines.size() * big.lineHeight() - gap - (int)unders.size() * text.lineHeight() - noteGap
		- (int)notes.size() * big.lineHeight()) / 2;
	c.clear(Black);
	for (const std::string& l : lines)
	{
		c.text(big, l, (c.width() - big.measure(l)) / 2, y + big.ascent(), White);
		y += big.lineHeight();
	}
	y += gap;
	for (const std::string& l : unders)
	{
		c.text(text, l, (c.width() - text.measure(l)) / 2, y + text.ascent(), TextGray);
		y += text.lineHeight();
	}
	y += noteGap;
	for (const std::string& l : notes)
	{
		c.text(big, l, (c.width() - big.measure(l)) / 2, y + big.ascent(), TextGray);
		y += big.lineHeight();
	}
}

namespace
{

// the small text's characters, parsed once from those built in (tools/make-label-cells.cpp has the format)
struct LabelCell
{
	int width = 0;
	std::vector<u32> pixels;
};
struct LabelCells
{
	int pad = 0;
	int height = 0;
	std::map<char, LabelCell> cells;
};

LabelCells parseCells(const u8 *at)
{
	LabelCells out;
	const auto take = [&at] {
		u32 value;
		std::memcpy(&value, at, sizeof(value));
		at += sizeof(value);
		return value;
	};
	out.pad = (int)take();
	out.height = (int)take();
	const u32 count = take();
	for (u32 i = 0; i < count; i++)
	{
		const char code = (char)take();
		LabelCell cell;
		cell.width = (int)take();
		cell.pixels.resize((size_t)cell.width * out.height);
		std::memcpy(cell.pixels.data(), at, cell.pixels.size() * sizeof(u32));
		at += cell.pixels.size() * sizeof(u32);
		out.cells[code] = std::move(cell);
	}
	return out;
}

const LabelCells& labelCells(bool panelSize)
{
	static const LabelCells small = parseCells(deadui_label_cells), panel = parseCells(deadui_panel_cells);
	return panelSize ? panel : small;
}

int labelWidth(const LabelCells& cells, const std::string& text)
{
	int width = cells.pad * 2;
	for (const char ch : text)
	{
		const auto cell = cells.cells.find(ch);
		if (cell != cells.cells.end())
			width += cell->second.width;
	}
	return width;
}

}	// namespace

std::vector<u32> label(const std::string& text, int& width, int& height, bool panelSize)
{
	const LabelCells& cells = labelCells(panelSize);
	width = labelWidth(cells, text);
	height = cells.height + cells.pad * 2;
	std::vector<u32> pixels((size_t)width * height, 0x202020);
	int x = cells.pad;
	for (const char ch : text)
	{
		const auto cell = cells.cells.find(ch);
		if (cell == cells.cells.end())
			continue;
		for (int y = 0; y < cells.height; y++)
			std::copy_n(&cell->second.pixels[(size_t)y * cell->second.width], cell->second.width,
					&pixels[(size_t)(y + cells.pad) * width + x]);
		x += cell->second.width;
	}
	return pixels;
}

std::vector<std::string> labelLines(const std::string& text, int maxWidth, bool panelSize)
{
	const LabelCells& cells = labelCells(panelSize);
	std::vector<std::string> lines;
	std::string line;
	for (size_t start = 0; start < text.size(); )
	{
		size_t end = text.find(' ', start);
		if (end == std::string::npos)
			end = text.size();
		const std::string word = text.substr(start, end - start);
		const std::string longer = line.empty() ? word : line + " " + word;
		if (!line.empty() && labelWidth(cells, longer) > maxWidth)
		{
			lines.push_back(line);
			line = word;
		}
		else
			line = longer;
		start = end + 1;
	}
	if (!line.empty())
		lines.push_back(line);
	return lines;
}

bool writeCounterCells(const std::string& file)
{
	FILE *f = std::fopen(file.c_str(), "wb");
	if (f == nullptr)
	{
		std::printf(DEADUI_APP_NAME ": counter cells: cannot write %s: %s\n", file.c_str(), std::strerror(errno));
		return false;
	}
	const size_t size = (size_t)(deadui_counter_cells_end - deadui_counter_cells);
	const bool written = std::fwrite(deadui_counter_cells, 1, size, f) == size;
	if (std::fclose(f) != 0 || !written)
	{
		std::printf(DEADUI_APP_NAME ": counter cells: %s not fully written\n", file.c_str());
		return false;
	}
	return true;
}

void drawMessage(Font& font, const std::string& message, int x, int y, int w, int h)
{
	// its lines, each broken to fit within the rectangle's padding
	std::vector<std::string> lines;
	for (size_t start = 0, end; start <= message.size(); start = end + 1)
	{
		end = message.find('\n', start);
		if (end == std::string::npos)
			end = message.size();
		for (const std::string& line : wrap(font, message.substr(start, end - start), w - (lay.padding + lay.buttonPadding) * 2))
			lines.push_back(line);
	}
	int top = y + (h - font.lineHeight() * (int)lines.size()) / 2;
	for (const std::string& line : lines)
	{
		st.canvas.text(font, line, x + (w - font.measure(line)) / 2, top + font.ascent(), White);
		top += font.lineHeight();
	}
}

std::vector<std::string> wrap(Font& font, const std::string& text, int width)
{
	std::vector<std::string> lines { "" };
	size_t pos = 0;
	while (pos < text.size())
	{
		size_t end = text.find(' ', pos);
		if (end == std::string::npos)
			end = text.size();
		const std::string word = text.substr(pos, end - pos);
		const std::string longer = lines.back().empty() ? word : lines.back() + " " + word;
		if (!lines.back().empty() && font.measure(longer) > width)
			lines.push_back(word);
		else
			lines.back() = longer;
		pos = end + 1;
	}
	return lines;
}

bool network()
{
	return st.network;
}

std::string networkStatus()
{
	return st.network ? "Network Connected" : "No internet connection";
}

std::string gameName(const std::string& path)
{
	const size_t slash = path.find_last_of('/');
	std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
	for (size_t dot; (dot = name.rfind('.')) != std::string::npos && name.size() - dot > 2 && name.size() - dot <= 5; )
		name.erase(dot);
	const std::string whole = name;
	for (size_t paren; (paren = name.find_last_of("([")) != std::string::npos && paren > 0; )
		name.erase(paren);
	name.erase(name.find_last_not_of(' ') + 1);
	return name.empty() ? whole : name;
}

}
