#include <utility>
#include <cstring>
#include <string>
#include <cerrno>
#include <unistd.h>
#include <fuse3/fuse.h>
#include <string>
#include <cctype>
#include <atomic>
#include <csignal>
#include <set>
#include "main.h"
#include "fs.h"
#include "fs_table.h"
#include "fs_leaf.h"
#include "fs_role.h"
#include "fs_room.h"
#include "ow_devices.h"
#include "plugins.h"
#include "switch_handler.h"
#include "ard_i2c.h"

using std::string;
extern Plugins plugins;
class OwDevices;
extern OwDevices ow;
class SwitchHandler;
extern SwitchHandler swHdl;

/* the running file system, from init() to destroy(); read by the
   signal handler of fs_stop() */
static std::atomic<struct fuse*> g_fuse{nullptr};
static volatile sig_atomic_t g_stop = 0;

static struct filetype root_dir[] = {
	{ ".", 0 },
	{ "..", 0 },
	{ "alarm", 0 },
	{ "uncached", 0 },
	{ "switches", 0 },
	/* the pins by role, see fs_role.h */
	{ "role", 0 },
	/* the pins by room, see fs_room.h */
	{ "rooms", 0 },
};

/* The pins by role and by room: /role and /rooms, see fs_role.h and
   fs_room.h; NOT_FOUND for a path in neither */
static int pins_attr(const string& path)
{
	int r = fs_role::attr(path);
	return r != fs_table::NOT_FOUND ? r : fs_room::attr(path);
}

static int pins_dir(const string& path, std::vector<string>& names)
{
	int r = fs_role::dir(path, names);
	return r != fs_table::NOT_FOUND ? r : fs_room::dir(path, names);
}

static int pins_read(const string& path, char* buf, size_t size, off_t offset)
{
	int r = fs_role::read(path, buf, size, offset);
	return r != fs_table::NOT_FOUND ? r : fs_room::read(path, buf, size, offset);
}

static int pins_write(const string& path, const char* buf, size_t size)
{
	int r = fs_role::write(path, buf, size);
	return r != fs_table::NOT_FOUND ? r : fs_room::write(path, buf, size);
}

static struct filetype settings[] = {
	{ ".", 0 },
	{ "..", 0 },
	/* a directory: one file per loaded plugin, see plugin_name() */
	{ "plugins", 0 },
};

/* Plugin management lives under here: the directory lists one regular
   file per loaded plugin, creating a file loads that plugin, and
   writing to one controls it (see fs_write). */
static const char plugin_dir[] = "/settings/plugins";

/* Splits a "/settings/plugins/<name>[/<a>[/<b>...]]" path into the
   plugin name and what is below it. False for anything else, including
   the plugin directory itself. */
static bool plugin_split(const char* path, string& name, std::vector<string>& rest)
{
	size_t len = strlen(plugin_dir);

	if (strncmp(path, plugin_dir, len) != 0 || path[len] != '/')
		return false;
	rest.clear();
	string p(path + len + 1);
	size_t pos = 0;
	bool first = true;
	while (pos <= p.size()) {
		size_t slash = p.find('/', pos);
		string part = p.substr(pos, slash == string::npos ? string::npos : slash - pos);
		if (part.empty())
			return false;
		if (first)
			name = std::move(part);
		else
			rest.push_back(std::move(part));
		first = false;
		if (slash == string::npos)
			break;
		pos = slash + 1;
	}

	return !name.empty();
}

/* Returns the plugin name for a "/settings/plugins/<name>" path, or an
   empty string for anything else - including the directory itself and
   anything below a plugin. */
static string plugin_name(const char* path)
{
	string name;
	std::vector<string> rest;

	if (!plugin_split(path, name, rest) || !rest.empty())
		return string();

	return name;
}

/* What a file below a plugin reads as: a string as it is, anything else
   as JSON, and a newline */
static string option_text(const json& v)
{
	return (v.is_string() ? v.get<string>() : v.dump()) + "\n";
}

/* The node of the plugin's settings at rest, nullptr if there is none.
   "config" is not one of them, it is the control file. */
static const json* option_node(const json& opts, const std::vector<string>& rest)
{
	const json* n = &opts;

	for (const auto& k : rest) {
		if (!n->is_object() || !n->contains(k))
			return nullptr;
		n = &(*n)[k];
	}
	return n;
}

/* a setting the plugin declares (see Plugin::options_schema()) is a
   file, also one whose value is a list or an object: its JSON. Not
   one declared with "tree": true - an object of it is a directory, its
   keys files, e.g. heating.js's rooms */
static bool schema_file(const string& pname, const std::vector<string>& rest)
{
	if (rest.empty())
		return false;
	// schema_of() gives a copy: kept while its node is looked at
	const json schema = plugins.schema_of(pname);
	const json* sc = Plugin::schema_at(schema, rest);
	return sc != nullptr && !sc->value("tree", false);
}

static void fs_dir_devs(fuse_fill_dir_t filler, void *buf, bool alarm = false);

/* path relative to the root as the plugin files have it: no leading or
   trailing '/' */
static string rel_path(string path)
{
	while (!path.empty() && path.front() == '/')
		path.erase(0, 1);
	while (!path.empty() && path.back() == '/')
		path.pop_back();
	return path;
}

/* The daemon's own entries a plugin file must not take, see
   IPluginFiles: the root, settings/ and status/ are shared, except for
   the files in them and the plugin directory; everything else of the
   daemon's is its own tree. */
bool fs_builtin_taken(const string& path)
{
	size_t slash = path.find('/');
	string first = path.substr(0, slash);

	if (first == "settings" || first == "status") {
		// the directory itself
		if (slash == string::npos)
			return true;
		string second = path.substr(slash + 1, path.find('/', slash + 1) - slash - 1);
		if (first == "settings" && second == "plugins")
			return true;
		// also a file of the daemon's on the way, "status/health/x"
		return fsLeaf.attr(path) != fs_table::NOT_FOUND;
	}
	for (const auto& s : root_dir)
		if (first == s.name)
			return true;
	if (first.rfind("bus.", 0) == 0)
		return true;
	// a device: "29.0701F8FE6677F4"
	if (first.size() == 17 && first[2] == '.')
		return true;
	return false;
}

/* "/alarm" lists the alarming devices; below it everything is the same
   as in the root, so "/alarm/<rom>/latch.0" is "/<rom>/latch.0".
   Every entry point maps the path through this first. */
static string alarm_alias(const char* path)
{
	static const char prefix[] = "/alarm/";

	if (strncmp(path, prefix, sizeof(prefix) - 1) == 0) {
		if (path[sizeof(prefix) - 1] == '\0')
			return string("/alarm");
		// keep the slash in front of what follows
		return string(path + sizeof(prefix) - 2);
	}
	return string(path);
}
static bool check_path(std::string &spath, const filetype &s, struct stat *st);

static bool extractBusNumber(string& path, int& busNumber)
{
	const string tag = "bus.";
	auto pos = path.find(tag);
	if (pos == string::npos)
		return false;

	size_t numStart = pos + tag.size();
	size_t numEnd = numStart;

	while (numEnd < path.size() && std::isdigit(path[numEnd]))
		++numEnd;

	if (numStart == numEnd)
		return false; // no number found

	busNumber = std::stoi(path.substr(numStart, numEnd - numStart));
	if (busNumber < 0 || busNumber >= MAX_BUS)
		return false;
	// erase "/bus.<number>/"
	path.erase(pos, numEnd - pos + 1);

	return true;
}

static bool extractRom(string& path, string& rom)
{
	auto pos = path.find("/");

	if (pos == 0) {
		// string of first /
		path.erase(pos, 1);
		// and search the next
		pos = path.find("/");
	}
	if (pos != string::npos)
		// string next /
		path.erase(pos, 1);
	pos = path.find(".");
	// now the rom must be between 0..pos and
	// must be 17 bytes 12.45 67 89 01 23 45 67
	if (pos == 2 && path.length() >= 17) {
		rom = path.substr(0, 17);
		if (path.length() > 17)
			path = path.erase(0, 17);
		//printf("%s %s %ld %ld\n", path.c_str(), rom.c_str(), pos, path.length());
		return true;
	}

	return false;
}

/* extract
*/
static bool extract_subpath(string& path, const char* subpart)
{
	auto pos = path.find(subpart);
	if (pos == string::npos)
		return false;
	pos = path.find("/");
	if (pos == 0) {
		// string of first /
		path.erase(pos, 1);
		// and search the next
		pos = path.find("/");
	}
	if (pos != string::npos)
		// string next /
		path.erase(pos, 1);
	pos = path.find(subpart);
	if (pos != string::npos) {
		// string next /
		path.erase(pos, strlen(subpart));
		return true;
	}

	return false;
}

static int fs_attr_rom(int bus, string spath, struct stat* st)
{
	(void)bus;
	const OwDev* dev = ow.find(spath);
	if (dev) {
		int attr = dev->fs_attr(spath);
		//printf("fs_getattr bus.%d.dev %s %d\n", bus, spath.c_str(), attr);
		if (attr > 0) {
			st->st_mode = S_IFREG | 0666;
			st->st_size = attr;
			st->st_nlink = 1;
			return 0;
		}
		if (attr == 0) {
			st->st_mode = S_IFDIR | 0777;
			st->st_nlink = 2;
			st->st_size = 0;
			return 0;
		}
	}
	return -ENOENT;
}

bool check_path(std::string &spath, const filetype &s, struct stat *st)
{
	if (spath == s.name)
	{
		if (s.suglen == 0)
		{
			st->st_mode = S_IFDIR | 0755;
			st->st_nlink = 2;
			return true;
		}
		else
		{
			st->st_mode = S_IFREG | 0666;
			st->st_nlink = 1;
			st->st_size = s.suglen;
			return true;
		}
	}

	return false;
}

static int fs_getattr(const char* path_in, struct stat* st, struct fuse_file_info*)
{
	string alias = alarm_alias(path_in);
	const char* path = alias.c_str();
	string spath(path);
	spath.erase(0, 1);
	memset(st, 0, sizeof(struct stat));

	// Directories
	if (strcmp(path, "/") == 0) {
		st->st_mode = S_IFDIR | 0755;
		st->st_nlink = 2;
		return 0;
	}
	// plugin files never clash with the daemon's (see fs_builtin_taken),
	// so they can be looked up by their exact path first
	{
		int attr = plugins.file_attr(rel_path(spath));
		if (attr > 0) {
			st->st_mode = S_IFREG | 0666;
			st->st_nlink = 1;
			st->st_size = attr;
			return 0;
		}
		if (attr == 0) {
			st->st_mode = S_IFDIR | 0755;
			st->st_nlink = 2;
			return 0;
		}
	}
	for (const auto& s : root_dir) {
		if (check_path(spath, s, st))
			return 0;
	}
	// a directory per loaded plugin, with its config and settings below.
	// Checked against the raw path before the settings block below,
	// which rewrites spath as it matches.
	{
		string pname;
		std::vector<string> rest;
		if (plugin_split(path, pname, rest)) {
			json cfg = plugins.config_of(pname);
			if (cfg.is_null())
				// no such plugin loaded; fs_create() is what adds one
				return -ENOENT;
			if (rest.empty()) {
				st->st_mode = S_IFDIR | 0755;
				st->st_nlink = 2;
				return 0;
			}
			if (rest.size() == 1 && rest[0] == "config") {
				st->st_mode = S_IFREG | 0666;
				st->st_nlink = 1;
				st->st_size = cfg.dump().size() + 1;
				return 0;
			}
			json opts = plugins.view_of(pname);
			const json* n = option_node(opts, rest);
			if (n == nullptr)
				return -ENOENT;
			if (n->is_object() && !schema_file(pname, rest)) {
				st->st_mode = S_IFDIR | 0755;
				st->st_nlink = 2;
			} else {
				st->st_mode = S_IFREG | 0666;
				st->st_nlink = 1;
				st->st_size = option_text(*n).size();
			}
			return 0;
		}
	}
	int attr = fsLeaf.attr(spath);
	if (attr > 0) {
		st->st_mode = S_IFREG | 0666;
		st->st_size = attr;
		st->st_nlink = 1;
		return 0;
	}
	if (attr == 0) {
		st->st_mode = S_IFDIR | 0755;
		st->st_nlink = 2;
		return 0;
	}
	attr = pins_attr(spath);
	if (attr != fs_table::NOT_FOUND) {
		if (attr < 0)
			return attr;
		if (attr == 0) {
			st->st_mode = S_IFDIR | 0755;
			st->st_nlink = 2;
		} else {
			st->st_mode = S_IFREG | 0666;
			st->st_nlink = 1;
			st->st_size = attr;
		}
		return 0;
	}
	if (extract_subpath(spath, "settings")) {
		for (const auto& s : settings)
			if (check_path(spath, s, st))
				return 0;
	}

	int bus;
	if (extractBusNumber(spath, bus)) {
		if (spath.length() > 0) {
			// below bus
			return fs_attr_rom(bus, std::move(spath), st);
		} else {
			st->st_mode = S_IFDIR | 0755;
			st->st_nlink = 0;
			st->st_size = 0;
			return 0;
		}
	}
	extract_subpath(spath, "uncached");
	// if alarm list only devices in alarm state
	// guess all ROMs
	for (int bus = 0; bus < ow.bus_count(); bus++)
		if (fs_attr_rom(bus, spath, st) == 0)
			return 0;
	int res = swHdl.fs_attr(spath);
	if (res > 0) {
		st->st_mode = S_IFREG | 0666;
		st->st_size = res;
		st->st_nlink = 1;
		return 0;
	}
	if (res == 0) {
		st->st_mode = S_IFDIR | 0777;
		st->st_nlink = 2;
		st->st_size = 0;
		return 0;
	}

	return -ENOENT;
}

static void fs_dir_devs(fuse_fill_dir_t filler, void *buf, bool alarm)
{
	for (int bus = 0; bus < ow.bus_count(); bus++)
	{
		std::vector<OwDev *> devs = ow.list_devices(bus);
		for (const auto &dev : devs) {
			if (alarm && !dev->alarm)
				continue;
			filler(buf, dev->rom.c_str(), nullptr, 0,
				   static_cast<fuse_fill_dir_flags>(0));
		}
	}
}

static int readdir_builtin(const char* path_in, void* buf, fuse_fill_dir_t filler,
					  off_t, struct fuse_file_info*, enum fuse_readdir_flags)
{
	bool ret;
	string alias = alarm_alias(path_in);
	const char* path = alias.c_str();
	string spath(path);
	spath.erase(0, 1);

	{
		std::vector<string> names;
		int res = pins_dir(spath, names);
		if (res != fs_table::NOT_FOUND) {
			for (const auto& n : names)
				filler(buf, n.c_str(), nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
			return res;
		}
	}
	ret = extract_subpath(spath, "uncached");
	if (ret) {
		if (spath.length() == 0) {
			logger.info("scanning ...");
			ow.search(true);
			fs_dir_devs(filler, buf, false);
		}
	}
	// only the directory itself, a device below it is an alias (see
	// alarm_alias()) and lists that device's own entries
	if (strcmp(path, "/alarm") == 0) {
		// no bus search: the alarm handling flags the devices as it
		// handles them, see SwitchHandler::dev_alarm()
		fs_dir_devs(filler, buf, true);
		return 0;
	}

	if (strcmp(path, "/") == 0) {
		for (int i = 0; i < ow.bus_count(); i++) {
			filler(buf, ("bus." + std::to_string(i)).c_str(), nullptr, 0,
				   static_cast<fuse_fill_dir_flags>(0));
		}
		fs_dir_devs(filler, buf, false);
		// standard entries
		for (const auto& s : root_dir)
			filler(buf, s.name, nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		for (const auto& n : fsLeaf.dir(string("")))
			filler(buf, n.c_str(), nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		return 0;
	}
	if (strcmp(path, "/settings") == 0) {
		for (const auto& s : settings)
			filler(buf, s.name, nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		for (const auto& n : fsLeaf.dir(string("settings")))
			filler(buf, n.c_str(), nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		return 0;
	}
	{
		string pname;
		std::vector<string> rest;
		if (plugin_split(path, pname, rest)) {
			json opts = plugins.view_of(pname);
			if (opts.is_null())
				return -ENOENT;
			const json* n = option_node(opts, rest);
			if (n == nullptr || !n->is_object() || schema_file(pname, rest))
				return -ENOTDIR;
			if (rest.empty())
				filler(buf, "config", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
			for (const auto& [key, v] : n->items()) {
				(void)v;
				if (rest.empty() && key == "config")
					continue;
				filler(buf, key.c_str(), nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
			}
			filler(buf, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
			filler(buf, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
			return 0;
		}
	}
	if (strcmp(path, plugin_dir) == 0) {
		for (const auto& name : plugins.names())
			filler(buf, name.c_str(), nullptr, 0,
				static_cast<fuse_fill_dir_flags>(0));
		filler(buf, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		filler(buf, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		return 0;
	}
	if (strcmp(path, "/status") == 0) {
		for (const auto& n : fsLeaf.dir(string("status")))
			filler(buf, n.c_str(), nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		filler(buf, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		filler(buf, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		return 0;
	}
	if (strcmp(path, "/switches") == 0) {
		std::vector<string> ls = swHdl.fs_dir(spath);

		for (const auto& s : ls) {
			filler(buf, s.c_str(), nullptr, 0,
				static_cast<fuse_fill_dir_flags>(0));
		}
		filler(buf, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		filler(buf, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		return 0;
	}
	int bus;
	ret = extractBusNumber(spath, bus);
	if (ret) {
		std::vector<OwDev*> devs = ow.list_devices(bus);
		for (const auto& dev : devs) {
			if (spath.length() > 0) {
			} else {
				// bus level
				// add device dir
				filler(buf, dev->rom.c_str(), nullptr, 0,
					static_cast<fuse_fill_dir_flags>(0));
			}
		}
	}
	if (spath.length() > 0) {
		// device level
		string rom;
		if (!extractRom(spath, rom))
			return -ENOENT;
		OwDev* dev = ow.find(rom);
		if (!dev)
			return -ENOENT;
		std::vector<string> ls = dev->fs_dir(spath);

		for (const auto& s : ls) {
			filler(buf, s.c_str(), nullptr, 0,
				static_cast<fuse_fill_dir_flags>(0));
		}
	}

	return 0;
	//return -ENOENT;
}

/* Passes the names on to FUSE once each, so the plugin directories can
   add theirs to a directory of the daemon's */
struct DirFill {
	void* buf;
	fuse_fill_dir_t filler;
	std::set<string> seen;
};

static int dir_fill(void* buf, const char* name, const struct stat* st, off_t off,
					enum fuse_fill_dir_flags flags)
{
	auto* d = static_cast<DirFill*>(buf);

	if (!d->seen.insert(name).second)
		return 0;
	return d->filler(d->buf, name, st, off, flags);
}

/* the daemon's entries, then those of the plugin files in that place */
static int fs_readdir(const char* path_in, void* buf, fuse_fill_dir_t filler,
					  off_t off, struct fuse_file_info* fi, enum fuse_readdir_flags flags)
{
	DirFill d{ buf, filler, {} };
	int res = readdir_builtin(path_in, &d, dir_fill, off, fi, flags);
	std::vector<string> names = plugins.file_dir(rel_path(alarm_alias(path_in)));

	if (names.empty())
		return res;
	if (res < 0) {
		// a directory only the plugins make up
		dir_fill(&d, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		dir_fill(&d, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
		res = 0;
	}
	for (const auto& n : names)
		dir_fill(&d, n.c_str(), nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
	return res;
}

static int fs_open(const char* path_in, struct fuse_file_info*)
{
	string alias = alarm_alias(path_in);
	const char* path = alias.c_str();
	string spath(path);
	spath.erase(0, 1);

	if (plugins.file_attr(spath) > 0)
		return 0;
	if (fsLeaf.open(spath) == 0)
		return 0;
	{
		int attr = pins_attr(spath);
		if (attr != fs_table::NOT_FOUND)
			return attr > 0 ? 0 : (attr == 0 ? -EISDIR : attr);
	}
	// a loaded plugin's control file; explicit rather than relying on
	// the SwitchHandler fallback at the end to wave it through
	{
		string pname;
		std::vector<string> rest;
		if (plugin_split(path, pname, rest))
			return 0;
	}

	int bus;
	extractBusNumber(spath, bus);
	extract_subpath(spath, "uncached");
	string rom;
	bool ret = extractRom(spath, rom);
	if (ret) {
		const OwDev* dev = ow.find(rom);
		if (dev) {
			// check if open works dev->fs_open(spath)
			return dev->fs_open(spath);
		}
	}
	if (swHdl.fs_open(spath) == 0)
		return 0;
	return -ENOENT;
}

static int fs_read(const char* path_in, char* buf, size_t size, off_t offset,
				   struct fuse_file_info*)
{
	string alias = alarm_alias(path_in);
	const char* path = alias.c_str();
	string spath(path);
	spath.erase(0, 1);
	// all of a plugin file comes with the first read
	if (plugins.file_attr(spath) > 0)
		return offset > 0 ? 0 : plugins.file_read(spath, buf, size);
	{
		int res = pins_read(spath, buf, size, offset);
		if (res != fs_table::NOT_FOUND)
			return res;
	}
	(void)offset;
	{
		int res = fsLeaf.read(spath, buf, size, false);
		if (res != fs_table::NOT_FOUND)
			return res;
	}
	// reading below a plugin: its config, or one of its settings
	{
		string pname;
		std::vector<string> rest;
		if (plugin_split(path, pname, rest)) {
			json cfg = plugins.config_of(pname);
			if (cfg.is_null())
				return -ENOENT;
			string s;
			if (rest.size() == 1 && rest[0] == "config") {
				s = cfg.dump() + "\n";
			} else {
				json opts = plugins.view_of(pname);
				const json* n = option_node(opts, rest);
				if (n == nullptr)
					return -ENOENT;
				if (n->is_object() && !schema_file(pname, rest))
					return -EISDIR;
				s = option_text(*n);
			}
			if (s.size() > size)
				return -EINVAL;
			memcpy(buf, s.c_str(), s.size());
			return s.size();
		}
	}
	if (extract_subpath(spath, "switches"))
		return swHdl.fs_read(spath, buf, size);
	int bus;
	string rom;
	bool uncached = false;
	if (extract_subpath(spath, "uncached")) {
		uncached = true;
	}
	extractBusNumber(spath, bus);
	bool ret = extractRom(spath, rom);
	if (ret && spath.length() > 0) {
		OwDev* dev = ow.find(rom);
		if (dev)
			return dev->fs_read(spath, buf, size, uncached);
	}

	return -ENOENT;
}


static int fs_write(const char* path_in, const char* buf, size_t size,
					off_t offset, struct fuse_file_info*)
{
	(void)offset;
	string alias = alarm_alias(path_in);
	const char* path = alias.c_str();
	string spath(path);
	spath.erase(0, 1);
	if (plugins.file_attr(spath) > 0)
		return plugins.file_write(spath, buf, size);
	{
		int res = fsLeaf.write(spath, buf, size);
		if (res != fs_table::NOT_FOUND)
			return res;
	}
	{
		int res = pins_write(spath, buf, size);
		if (res != fs_table::NOT_FOUND)
			return res;
	}
	// Writes below a plugin: commands to its config file, a value to
	// one of its settings. "/settings/plugins" and the plugin directories
	// are directories, the kernel refuses to open those for writing.
	{
		string pname;
		std::vector<string> rest;
		if (plugin_split(path, pname, rest) && !rest.empty()) {
			string cmd(buf, size);
			if (!(rest.size() == 1 && rest[0] == "config")) {
				int r = plugins.option_set(pname, rest, cmd);
				return r == 0 ? (int)size : r;
			}
			// trim the newline a shell redirect adds
			while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r'))
				cmd.pop_back();

			if (cmd == "rm")
				return plugins.remove(std::move(pname)) == 0 ? (int)size : -ENOENT;
			if (cmd == "reload") {
				plugins.reload();
				return size;
			}
			// a whole new config, as data.json would hand it over
			if (!cmd.empty() && cmd.front() == '{') {
				int r = plugins.config_replace(pname, cmd);
				return r == 0 ? (int)size : r;
			}
			logger.warn("plugins: unknown command '" + cmd + "', expected rm, reload or a JSON object");
			return -EINVAL;
		}
	}
	int bus;
	extractBusNumber(spath, bus);
	string rom;
	int ret = extractRom(spath, rom);
	if (ret) {
		OwDev* dev = ow.find(rom);
		if (dev) {
			ret = dev->fs_write(spath, buf, size);
			return ret;
		}
	}
	if (extract_subpath(spath, "switches"))
		return swHdl.fs_write(spath, buf, size);

	return -ENOENT;
}

/* Loads a plugin: what "touch /settings/plugins/<name>" and
   "mkdir /settings/plugins/<name>" do */
static int plugin_add(const string& pname)
{
	switch (plugins.add(pname)) {
		case 0:
			logger.info("plugins: loaded " + pname);
			return 0;
		case 1:
			// already loaded, treat as success so touch stays idempotent
			return 0;
		default:
			// no such library, or it failed to load
			return -ENOENT;
	}
}

static int plugin_remove(const string& pname)
{
	if (plugins.remove(pname) != 0)
		return -ENOENT;
	logger.info("plugins: unloaded " + pname);

	return 0;
}

/* Creating a file under the plugins directory loads that plugin, which
   is what makes "touch /settings/plugins/<name>" the way to add one.
   Below a plugin it starts a setting the plugin allows to be new (a
   script's options). Nothing else in this filesystem is creatable. */
static int fs_create(const char* path, mode_t, struct fuse_file_info*)
{
	string pname;
	std::vector<string> rest;

	if (!plugin_split(path, pname, rest))
		return -EPERM;
	if (rest.empty())
		return plugin_add(pname);
	if (rest.size() == 1 && rest[0] == "config")
		return -EEXIST;
	// the value is written next
	return plugins.option_set(pname, rest, "", true);
}

/* "mkdir /settings/plugins/<name>" loads a plugin as well, the entry
   is a directory once it is */
static int fs_mkdir(const char* path, mode_t)
{
	string pname = plugin_name(path);

	if (pname.empty())
		return -EPERM;
	return plugin_add(pname);
}

/* Unloading: "rmdir /settings/plugins/<name>" (rm -r), or unlink for
   what was "rm <name>" while the entry was a file. Below a plugin it is
   up to the plugin, see Plugin::option_remove() (a script of the
   jsengine). Nothing else in this filesystem is removable. */
static int plugin_rm(const char* path)
{
	string pname;
	std::vector<string> rest;

	if (!plugin_split(path, pname, rest))
		return -EPERM;
	if (rest.empty())
		return plugin_remove(pname);
	if (rest.size() == 1 && rest[0] == "config")
		return -EPERM;
	return plugins.option_remove(pname, rest);
}

static int fs_rmdir(const char* path)
{
	return plugin_rm(path);
}

static int fs_unlink(const char* path)
{
	return plugin_rm(path);
}

/* touch() sets the timestamps right after opening the file; without
   this it would fail on that step even though the plugin did load.
   Timestamps are not stored, so this only has to succeed.
 *
 * It is also how "touch" on an *existing* plugin reloads it: because
 * the entry is already there the kernel resolves it and calls open() +
 * utimens(), never create(), so this is the only hook that sees it.
 * Only the plugin's own entry: touching one of its settings reloads
 * nothing. */
static int fs_utimens(const char* path, const struct timespec[2], struct fuse_file_info*)
{
	string pname = plugin_name(path);

	if (!pname.empty()) {
		plugins.reload(pname);
	}

	return 0;
}

static void* init(struct fuse_conn_info*, struct fuse_config*)
{
	struct fuse* f = fuse_get_context()->fuse;

	g_fuse = f;
	// a stop that came before the loop ran
	if (g_stop)
		fuse_exit(f);
	return nullptr;
}

static void destroy(void*)
{
	g_fuse = nullptr;
}

/* Ends the loop of fuse_main(), from a signal handler too: fuse_exit()
   only sets a flag, as libfuse's own handler does */
void fs_stop()
{
	struct fuse* f = g_fuse.load();

	g_stop = 1;
	if (f)
		fuse_exit(f);
}

void fs_init(fuse_operations* fs_ops) {
	fs_ops->getattr = fs_getattr;
	fs_ops->readdir = fs_readdir;
	fs_ops->create	= fs_create;
	fs_ops->unlink	= fs_unlink;
	fs_ops->mkdir	= fs_mkdir;
	fs_ops->rmdir	= fs_rmdir;
	fs_ops->utimens = fs_utimens;
	fs_ops->open	= fs_open;
	fs_ops->read	= fs_read;
	fs_ops->write   = fs_write;
	fs_ops->init	= init;
	fs_ops->destroy	= destroy;
}
