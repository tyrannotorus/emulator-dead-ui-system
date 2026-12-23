// SPDX-License-Identifier: MIT
// Copyright 2026 tyrannotorus, from Dead UI System: https://github.com/tyrannotorus/emulator-dead-ui-system
//
// The emulator's settings: one list, shown the same in the emulator and in a recomp module, from pages(), defined in
// the emulator's own sources. The emulator shows and changes its own settings as it plays; a module keeps them in
// emu.cfg, the emulator's file, for the emulator's next start (the two never run at once). Each game has its own
// values over emu.cfg's, the defaults (game() below).
#pragma once
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace deadui::options
{

// a setting as emu.cfg keeps it, [section] key = value: a number, or yes/no for a flag
struct Setting
{
	const char *section;
	const char *key;
	const char *name;
	const char *desc;
	std::vector<std::pair<const char *, int>> choices;	// label, value
	bool flag;
	int fallback;		// the emulator's default, for a file without it
};

// the app's own row on a page, under its settings and above Save as default: does something (A)
struct Action
{
	const char *name;
	const char *desc;
	std::function<void()> run;
	std::function<bool()> available;	// while false: greyed (unset: always)
};

// the app's own choice on a page, under its settings: Left/Right picks one of its values, kept by the app, never in a
// settings file nor in Save as default; its values and the one shown read as the page opens
struct Choice
{
	const char *name;
	const char *desc;
	std::function<std::vector<std::string>()> values;
	std::function<int()> get;			// the value shown as the page opens
	std::function<void(int)> set;		// a value picked
	std::function<bool()> available;	// while false: greyed (unset: always)
};

// Console (the console's own settings), Emulator (the emulator's)
struct Page
{
	const char *name;
	const char *desc;
	std::vector<Setting> settings;
	std::vector<Action> actions = {};
	std::vector<Choice> choices = {};	// shown under its settings, above its actions
};
// the emulator's settings: defined by the emulator
const std::vector<Page>& pages();

// where the values are: the emulator's settings, or emu.cfg
struct Store
{
	std::function<int(const Setting&)> get;
	std::function<void(const Setting&, int)> set;	// kept at once
};
// emu.cfg in the emulator's home (recomp::home()), read and written as the emulator reads it
Store file();

// Each game's own values: games/<disc id>.cfg in the emulator's home, as emu.cfg, with only what differs from emu.cfg
// (the defaults). A setting only some games have is in the "game" section, never a default: its fallback is.
// the game played, by its disc id, before its settings are read ("": none, a change is a default)
void setGame(const std::string& discId);
bool hasGame();
// a file of the game's own beside its settings, games/<disc id><suffix> (".controls.cfg"): "" without a game
std::string gameFile(const std::string& suffix);
// a value as the game plays it: the game's, else the default; a change kept for the game (one back to the default
// dropped from its file)
Store game();
// a page's settings, as the game has them, as the defaults for every game: each game's own values of them are dropped
// (a setting only some games have stays the game's)
void saveAsDefault(const Page& page);
// this game's own settings, at the end of one of pages() (by its name), before Options is shown
void addGameSettings(const char *page, std::vector<Setting> settings);
// pages() with the game's own settings: Options' pages
const std::vector<Page>& gamePages();

}
