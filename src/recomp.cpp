// SPDX-License-Identifier: MIT
// Copyright 2026 tyrannotorus, from Dead UI System: https://github.com/tyrannotorus/emulator-dead-ui-system
#include "host.h"
#include "recomp.h"
#include "ui.h"

#include <algorithm>
#include <cerrno>
#include <sys/stat.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>

#include <dirent.h>
#include <unistd.h>

namespace deadui::recomp
{
namespace
{


std::string trim(const std::string& s)
{
	const size_t start = s.find_first_not_of(" \t\r\n");
	if (start == std::string::npos)
		return "";
	return s.substr(start, s.find_last_not_of(" \t\r\n") - start + 1);
}

std::vector<std::string> split(const std::string& s, char by)
{
	std::vector<std::string> parts;
	for (size_t start = 0, end; start <= s.size(); start = end + 1)
	{
		end = s.find(by, start);
		if (end == std::string::npos)
			end = s.size();
		parts.push_back(trim(s.substr(start, end - start)));
	}
	return parts;
}

std::string storeFile()
{
	return home() + "/recomp.cfg";
}

std::string modulesDir()
{
	return home() + "/recomp";
}

bool gone(const std::string& path)
{
	return access(path.c_str(), F_OK) != 0 && errno == ENOENT;
}

std::map<std::string, std::string>& store()
{
	static std::map<std::string, std::string> values;
	static bool loaded = false;
	if (!loaded)
	{
		for (const auto& kv : keyValues(readText(storeFile())))
			values[kv.first] = kv.second;
		loaded = true;
	}
	return values;
}

}	// namespace

std::string readText(const std::string& file)
{
	FILE *f = std::fopen(file.c_str(), "r");
	if (f == nullptr)
		return "";
	std::string text;
	char buf[1024];
	while (const size_t n = std::fread(buf, 1, sizeof(buf), f))
		text.append(buf, n);
	std::fclose(f);
	return text;
}

std::vector<std::pair<std::string, std::string>> keyValues(const std::string& text)
{
	std::vector<std::pair<std::string, std::string>> lines;
	for (size_t start = 0, end; start < text.size(); start = end + 1)
	{
		end = text.find('\n', start);
		if (end == std::string::npos)
			end = text.size();
		const std::string line = trim(text.substr(start, end - start));
		const size_t eq = line.find('=');
		if (line.empty() || line[0] == '#' || eq == std::string::npos)
			continue;
		lines.emplace_back(trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
	}
	return lines;
}

std::string home()
{
	const char *dir = std::getenv(DEADUI_HOME_ENV);
	return dir != nullptr ? dir : ".";
}

static std::function<std::string(const std::string&)> discNamer;

void setDiscId(std::function<std::string(const std::string&)> namer)
{
	discNamer = std::move(namer);
}

std::string discId(const std::string& path)
{
	return discNamer ? discNamer(path) : chdSha1(path);
}

std::string chdSha1(const std::string& path)
{
	unsigned char h[104];
	FILE *f = std::fopen(path.c_str(), "rb");
	if (f == nullptr)
		return "";
	const bool read = std::fread(h, 1, sizeof(h), f) == sizeof(h);
	std::fclose(f);
	// "MComprHD", the header's length, its version (5): the SHA-1 of the data and metadata at 84
	if (!read || std::memcmp(h, "MComprHD", 8) != 0 || h[12] != 0 || h[13] != 0 || h[14] != 0 || h[15] != 5)
		return "";
	static const char hex[] = "0123456789abcdef";
	std::string s;
	for (int i = 84; i < 104; i++)
	{
		s += hex[h[i] >> 4];
		s += hex[h[i] & 15];
	}
	return s;
}

std::string platform()
{
	const char *p = std::getenv("PLATFORM");
	return p != nullptr ? p : "";
}

bool forThisHandheld(const std::vector<std::string>& platforms)
{
	const std::string here = platform();
	if (platforms.empty())
		return here == "tg5040";
	return std::find(platforms.begin(), platforms.end(), here) != platforms.end();
}

bool readManifest(const std::string& file, Module& module)
{
	module = Module();
	std::vector<std::string> ownKeys;	// the keys of this handheld's own settings
	std::vector<std::string> ownControls;	// and of its own controls
	module.dir = file.substr(0, file.find_last_of('/'));
	for (const auto& kv : keyValues(readText(file)))
	{
		if (kv.first == "id")
			module.id = kv.second;
		else if (kv.first == "name")
			module.name = kv.second;
		else if (kv.first == "title")
			module.title = kv.second;
		else if (kv.first == "version")
			module.version = kv.second;
		else if (kv.first == "exec")
			module.exec = kv.second;
		else if (kv.first == "host")
			module.host = std::atoi(kv.second.c_str());
		else if (kv.first == "disc")
			module.discs.push_back(kv.second);
		else if (kv.first == "control" || kv.first == "control." + platform())
		{
			const std::vector<std::string> fields = split(kv.second, '|');
			if (fields.size() != 3)
				continue;
			// this handheld's own control takes the place of a plain one with its key, whichever comes first
			const bool own = kv.first != "control";
			Control control { fields[0], fields[1], fields[2] };
			const auto same = std::find_if(module.controls.begin(), module.controls.end(), [&control](const Control& c) {
				return c.key == control.key;
			});
			const bool sameIsOwn = std::find(ownControls.begin(), ownControls.end(), control.key) != ownControls.end();
			if (own)
				ownControls.push_back(control.key);
			if (same != module.controls.end() && own)
				*same = std::move(control);
			else if (same == module.controls.end() || !sameIsOwn)
				module.controls.push_back(std::move(control));
		}
		else if (kv.first == "platform")
		{
			for (const std::string& p : split(kv.second, ','))
				if (!p.empty())
					module.platforms.push_back(p);
		}
		else if (kv.first == "setting" || kv.first == "setting." + platform())
		{
			const std::vector<std::string> fields = split(kv.second, '|');
			if (fields.size() != 4 && fields.size() != 5)
				continue;
			Setting setting { fields[0], fields[1], {}, fields[3], fields.size() == 5 ? fields[4] : "" };
			for (const std::string& choice : split(fields[2], ','))
			{
				const size_t eq = choice.find('=');
				if (eq != std::string::npos)
					setting.values.emplace_back(trim(choice.substr(0, eq)), trim(choice.substr(eq + 1)));
			}
			if (setting.values.empty())
				continue;
			// this handheld's own row takes the place of a plain one with its key, whichever comes first
			const bool own = kv.first != "setting";
			const auto same = std::find_if(module.settings.begin(), module.settings.end(), [&setting](const Setting& s) {
				return s.key == setting.key;
			});
			const bool sameIsOwn = std::find(ownKeys.begin(), ownKeys.end(), setting.key) != ownKeys.end();
			if (own)
				ownKeys.push_back(setting.key);
			if (same != module.settings.end() && own)
				*same = std::move(setting);
			else if (same == module.settings.end() || !sameIsOwn)
				module.settings.push_back(std::move(setting));
		}
	}
	return !module.id.empty() && !module.exec.empty() && !module.discs.empty();
}

std::vector<Module> allInstalled()
{
	std::vector<Module> modules;
	const std::string dir = modulesDir();
	DIR *d = opendir(dir.c_str());
	if (d == nullptr)
		return modules;
	while (const dirent *e = readdir(d))
	{
		if (e->d_name[0] == '.')
			continue;
		Module m;
		if (readManifest(dir + "/" + e->d_name + "/module.cfg", m) && m.id == e->d_name
				&& access((m.dir + "/" + m.exec).c_str(), X_OK) == 0)
			modules.push_back(std::move(m));
	}
	closedir(d);
	return modules;
}

std::vector<Module> installedFor(const std::string& discSha1)
{
	std::vector<Module> modules;
	if (discSha1.empty())
		return modules;
	for (Module& m : allInstalled())
		if (forThisHandheld(m.platforms) && std::find(m.discs.begin(), m.discs.end(), discSha1) != m.discs.end())
			modules.push_back(std::move(m));
	std::sort(modules.begin(), modules.end(), [](const Module& a, const Module& b) {
		return (a.title.empty() ? a.name : a.title) < (b.title.empty() ? b.name : b.title);
	});
	return modules;
}

static std::string running;

void setRunning(const std::string& id)
{
	running = id;
}

std::string runningModule()
{
	return running;
}

void runChosen(const std::string& disc, std::vector<ui::Item> pages)
{
	const std::vector<Module> modules = installedFor(discId(disc));
	const auto chosen = std::find_if(modules.begin(), modules.end(), [](const Module& m) {
		return get("core." + m.id) == "recomp";
	});
	if (chosen == modules.end())
		return;
	const int code = host::run(*chosen, disc, std::move(pages));
	std::fflush(stdout);
	std::exit(code);
}

std::string get(const std::string& key, const std::string& def)
{
	const auto it = store().find(key);
	return it != store().end() ? it->second : def;
}

namespace
{

// key = value lines, through a new file: never half written
void writeKeys(const std::string& file, const std::map<std::string, std::string>& values)
{
	const std::string temp = file + ".new";
	FILE *f = std::fopen(temp.c_str(), "w");
	bool written = f != nullptr;
	if (f != nullptr)
	{
		for (const auto& kv : values)
			std::fprintf(f, "%s = %s\n", kv.first.c_str(), kv.second.c_str());
		written = std::fflush(f) == 0 && fsync(fileno(f)) == 0;
		std::fclose(f);
	}
	if (written)
		std::rename(temp.c_str(), file.c_str());
	else
	{
		std::remove(temp.c_str());
		std::printf(DEADUI_APP_NAME ": %s cannot be written: the change is not kept\n", file.c_str());
		std::fflush(stdout);
	}
}

// a module's settings, each read once from its folder of saves
std::map<std::string, std::map<std::string, std::string>> moduleValues;

std::string moduleFolder(const std::string& id)
{
	return home() + "/recomp-data/" + id;
}

std::map<std::string, std::string>& moduleStore(const std::string& id)
{
	const auto found = moduleValues.find(id);
	if (found != moduleValues.end())
		return found->second;
	std::map<std::string, std::string>& values = moduleValues[id];
	for (const auto& kv : keyValues(readText(moduleFolder(id) + "/settings.cfg")))
		values[kv.first] = kv.second;
	return values;
}

// what is kept of a module dropped: its core here, and its settings, which went with its folder
void forget(const std::string& id)
{
	moduleValues.erase(id);
	store().erase("core." + id);
	writeKeys(storeFile(), store());
}

}	// namespace

void set(const std::string& key, const std::string& value)
{
	store()[key] = value;
	writeKeys(storeFile(), store());
}

std::string moduleGet(const std::string& id, const std::string& key, const std::string& def)
{
	const std::map<std::string, std::string>& values = moduleStore(id);
	const auto it = values.find(key);
	return it != values.end() ? it->second : def;
}

void moduleSet(const std::string& id, const std::string& key, const std::string& value)
{
	std::map<std::string, std::string>& values = moduleStore(id);
	values[key] = value;
	mkdir((home() + "/recomp-data").c_str(), 0755);
	mkdir(moduleFolder(id).c_str(), 0755);
	writeKeys(moduleFolder(id) + "/settings.cfg", values);
}

bool removeTree(const std::string& path)
{
	DIR *d = opendir(path.c_str());
	if (d == nullptr)
		return std::remove(path.c_str()) == 0 || gone(path);
	while (const dirent *e = readdir(d))
	{
		if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0)
			continue;
		removeTree(path + "/" + e->d_name);
	}
	closedir(d);
	return rmdir(path.c_str()) == 0 || gone(path);
}

void markForDeletion(const std::string& id)
{
	const std::string mark = modulesDir() + "/" + id + ".delete";
	if (FILE *f = std::fopen(mark.c_str(), "w"))
	{
		fsync(fileno(f));
		std::fclose(f);
	}
}

bool deleteModule(const std::string& id)
{
	if (id.empty() || id.find('/') != std::string::npos || id[0] == '.')
		return false;
	markForDeletion(id);
	// out of sight first (installed() reads <id>/ only), then removed
	const std::string dir = modulesDir() + "/" + id;
	const std::string old = dir + ".old";
	removeTree(old);
	std::rename(dir.c_str(), old.c_str());
	const std::string data = home() + "/recomp-data/" + id;
	const bool all = removeTree(old) && removeTree(dir) && removeTree(data);
	forget(id);
	if (all)
		std::remove((dir + ".delete").c_str());
	sync();
	std::printf(DEADUI_APP_NAME ": recomp module %s %s\n", id.c_str(), all ? "deleted" : "not all deleted");
	return all;
}

void tidy()
{
	// the list earlier versions kept on the card: a module built then would take it for the store's
	std::remove((home() + "/recomp-catalog.cfg").c_str());
	const std::string dir = modulesDir();
	DIR *d = opendir(dir.c_str());
	if (d == nullptr)
		return;
	std::vector<std::string> names;
	while (const dirent *e = readdir(d))
		names.push_back(e->d_name);
	closedir(d);
	for (const std::string& name : names)
	{
		const size_t dot = name.find_last_of('.');
		if (dot == std::string::npos || dot == 0)
			continue;
		const std::string kind = name.substr(dot);
		if (kind == ".delete")
			deleteModule(name.substr(0, dot));
		else if (kind == ".download" || kind == ".new" || kind == ".old")
		{
			removeTree(dir + "/" + name);
			std::printf(DEADUI_APP_NAME ": %s/%s left by an install cut short: removed\n", dir.c_str(), name.c_str());
		}
	}
}

}
