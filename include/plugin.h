#pragma once

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <vector>
#include "nlohmann/json.hpp"
#include "logger.h"
#include "interface/devices.h"

using json = nlohmann::json;
using std::string;

/* FNV-1a over a file's contents, used to tell a rebuilt plugin or an
   edited script from an unchanged one. Not a security check - it only
   has to notice our own rebuilds - so no crypto dependency. Unlike
   mtime it also does not fire on every scp, which rewrites timestamps
   even when the bytes are identical. Returns 0 if the file cannot be
   read. Header only so plugins can use it as well as the loader. */
inline uint64_t file_hash(const std::filesystem::path& p)
{
	std::ifstream f(p, std::ios::binary);
	uint64_t h = 0xcbf29ce484222325ULL;
	char buf[4096];

	if (!f)
		return 0;
	while (f.read(buf, sizeof(buf)) || f.gcount()) {
		std::streamsize n = f.gcount();
		for (std::streamsize i = 0; i < n; i++) {
			h ^= (uint8_t)buf[i];
			h *= 0x100000001b3ULL;
		}
		if (!f)
			break;
	}

	return h;
}

enum action_code {
	ACT_CFG_LOAD = 0,
	ACT_CFG_SAVE = 1,
	ACT_INITIALIZED = 2,
	ACT_READY = 3,
	ACT_PERIODIC_SECOND = 4,
	ACT_ALARM_BEFORE = 6,
	ACT_ALARM_AFTER = 7,
	ACT_DEV_CHANGE = 8,
	ACT_DEV_WATCHDOG = 9,
	ACT_DEV_WARN = 10,
	/* an event line or a data point (see Logger::point()), handed on
	   with the next second: data {"line": "<kind> key=value ...",
	   "kind": "<kind>", "ts": ms since 1970 when it happened,
	   "logged": false for a point} */
	ACT_EVENT = 11
};

/* Payload handed to Plugin::action().
   data is owned by the host and is only valid for the duration of the
   call - copy anything that has to outlive it. */
struct ActionEvent {
	/* what happened, one of the ACT_* codes */
	int code;
	/* action specific scalar, e.g. the bus number for the alarm
	   actions, 0 when the action carries no scalar */
	int val;
	/* optional structured payload (device rom, changed pio, ...),
	   nullptr when the action carries no data */
	const json* data;
};

class Plugin;

/* Files a plugin adds to the file system. A path is relative to the
   root, with '/' between directories: "status/my_stuff" shows up as
   /status/my_stuff, next to the built-in status files. The directories
   on the way are made up from the paths, only reads and writes of the
   files themselves reach the plugin (Plugin::fs_read()/fs_write()).

   The root, settings/ and status/ can be shared with the daemon, its
   own files there cannot be taken; switches/, role/, rooms/, alarm/,
   bus.<n>/ and the devices are the daemon's alone. The files of a plugin go
   away with it when it is unloaded or reloaded. */
class IPluginFiles {
public:
	virtual ~IPluginFiles() {}
	/* Adds a file of owner. size is what it is listed with and the most
	   a read returns, at least 1; adding a path of owner again only
	   updates its size. False when the path is taken (by the daemon or
	   another plugin, as a file or as a directory) or not a valid one. */
	virtual bool file_add(Plugin* owner, const string& path, int size) = 0;
	/* Removes a file of owner again, false if it has none at path */
	virtual bool file_remove(Plugin* owner, const string& path) = 0;
	/* Writes to a file of any plugin, as a write through the file
	   system would: how one plugin hands another something to do (the
	   scripts' ow.notify() writes to telegram/send). Returns what the
	   owner's fs_write() does, -ENOENT when no plugin has the path. */
	virtual int file_write(const string& path, const char* buf, size_t size) = 0;
	/* Reads a file of any plugin, as a read through the file system
	   would: the bytes read or a negative errno, -ENOENT when no plugin
	   has the path. Like file_write() only from the plugin's own calls
	   (action(), fs_read(), ...): it takes the host's plugin lock, a
	   thread of the plugin's own waiting for it can deadlock with
	   exit(). */
	virtual int file_read(const string& path, char* buf, size_t size) = 0;
	/* Every setting for a settings page, see Plugins::settings_all():
	   [{"name": "web", "schema": {...}, "options": {...}}, ...], the
	   daemon's own first as "in10dfs". Only from action(), like
	   file_read(). */
	virtual json settings_all() { return json::array(); }
	/* A setting written as from the settings page: what a write to
	   settings/plugins/<plugin>/<path...> does ("in10dfs": settings/<key>).
	   0 or a negative errno. Only from action(). */
	virtual int setting_write(const string& plugin, const std::vector<string>& path, const string& text)
	{
		(void)plugin; (void)path; (void)text;
		return -ENOSYS;
	}
	/* The paths of all plugins' files below prefix ("web/"), sorted */
	virtual std::vector<string> file_list(const string& prefix)
	{
		(void)prefix;
		return {};
	}
};

class Plugin {
public:
	string name;
	std::filesystem::path lib_path;
	void* handle;
	/* set by the host before init(), for adding files */
	IPluginFiles* files = nullptr;

	virtual ~Plugin() {}
	virtual void init(ILogger* logger, IDevices *devices) = 0;
	// Called when the plugin is being unloaded
	virtual void exit() = 0;
	virtual void info() = 0;
	/* called on various events, ev.code is one of:
		0 - config load
		1 - config save
		2 - initialized (after init and plugins_init)
		3 - devices ready for access
		4 - every second (for regular tasks)
		6 - on alarm (before default handling), ev.val = bus number
	     returns 0 for ok and no action
			< 0 for error
			> 0 for more action needed (e.g. updating)
		7 - on alarm (after default handling), ev.val = bus number
		 returns:
			< 0 - error, no further action, abort
			0 - ok, nothing done and continue processing alarms (default)
			1 - Handled, continue processing alarms
			2 - Handled and no more action allowed, stop processing alarms
		8 - a device changed, ev.data: bus, type, rom and the new state;
		    "state": "stale", "running" (no longer stale) or
		    "unplugged" (removed), see OwDev::stale and OwDev::removed
		9 - a ds2408 was reset by its watchdog, ev.val = bus number,
		    ev.data: bus, type, rom, status (0x88 watchdog, 0x80
		    power-on or brown-out), brightness, threshold. Its cached
		    outputs, levels, threshold and brightness are already
		    restored; the place to hand it a current brightness.
		10 - a device had a problem worth telling someone about, ev.val
		    = bus number, ev.data: bus, type, rom, kind and msg. kind:
		    "crc" - a bad CRC, the reading was dropped or retried;
		    "crc_failed" - a ds2408 register read failed its CRC on
		    every retry, the cached state is stale. Raised next to the
		    log line that says the same, once the device is unlocked,
		    like ACT_DEV_CHANGE.
	*/
	virtual int action(const ActionEvent& ev) = 0;

	// config data set and get...
	virtual json config_get() const = 0;
	virtual void config_set(const json& j) = 0;

	/* The settings as the file system shows them below
	   settings/plugins/<name>/: an object, each member that is an
	   object is a directory, any other value a file. By default the
	   config itself; a plugin whose config is not shaped that way (the
	   scripting plugin: a list of scripts) gives a view of it. */
	virtual json options_get() const { return config_get(); }

	/* What the settings are, for the settings page and for the files of
	   the ones not set: a tree like options_get(), each setting an
	   object with "default" (or "type" without one), and optionally
	   "doc", "type" ("number", "string", "bool", "json"), "min", "max",
	   "unit", "enum" (the values it takes), "secret": true (shown
	   masked) and "web": false (not changed from the page). An object
	   without "default" or "type" is a group, like a directory. Null
	   when the plugin does not tell. */
	virtual json options_schema() const { return json(); }

	/* the setting at path in a schema, nullptr when it has none */
	static const json* schema_at(const json& schema, const std::vector<string>& path)
	{
		const json* n = &schema;
		for (const auto& k : path) {
			if (!n->is_object() || n->contains("default") || n->contains("type") || !n->contains(k))
				return nullptr;
			n = &(*n)[k];
		}
		return n->is_object() && (n->contains("default") || n->contains("type")) ? n : nullptr;
	}
	/* A write to the file at path (the keys from the top of
	   options_get()) with value; create when the file is new. 0, or a
	   negative errno: -ENOENT for a setting the plugin does not have,
	   -EISDIR for an object, -EINVAL for a value it cannot take. By
	   default the value replaces the one in config_get() and the result
	   goes through config_set(). */
	virtual int option_set(const std::vector<string>& path, const json& value, bool create)
	{
		json cfg = config_get();
		json* node = &cfg;

		if (path.empty())
			return -EISDIR;
		for (size_t i = 0; i < path.size(); i++) {
			if (!node->is_object())
				return -ENOENT;
			if (!node->contains(path[i])) {
				// one the schema has: set the first time now
				if (schema_at(options_schema(), path) != nullptr) {
					(*node)[path[i]] = i + 1 == path.size() ? json(nullptr) : json::object();
				} else {
					if (!create || i + 1 != path.size())
						return -ENOENT;
					return -EPERM;
				}
			}
			node = &(*node)[path[i]];
		}
		if (node->is_object() && schema_at(options_schema(), path) == nullptr)
			return -EISDIR;
		*node = value;
		config_set(cfg);
		return 0;
	}

	/* An rmdir or rm of path (the keys from the top of options_get(),
	   as for option_set()): 0, or a negative errno; -EPERM by default,
	   nothing below a plugin can be removed. The scripting plugin
	   stops a script this way. */
	virtual int option_remove(const std::vector<string>& path)
	{
		(void)path;
		return -EPERM;
	}

	/* A read or write of one of the files added through files, path as
	   it was added. Return the bytes read (at most size) or taken, or a
	   negative errno. Only the start of a file is read: one call
	   returns all of it. */
	virtual int fs_read(const string& path, char* buf, size_t size)
	{
		(void)path; (void)buf; (void)size;
		return -ENOENT;
	}
	virtual int fs_write(const string& path, const char* buf, size_t size)
	{
		(void)path; (void)buf; (void)size;
		return -EACCES;
	}
};

// Define the signature of the factory function
typedef Plugin* (*create_t)();
typedef void (*destroy_t)(Plugin*);
