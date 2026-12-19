#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <chrono>
#include <iostream>
#include <filesystem>
#include <unistd.h>
#include <limits.h>
#include <algorithm>
#include <set>

// plugin loader
#include <dlfcn.h> // Unix dynamic loading
#include "main.h"
#include "fs.h"
#include "ow_devices.h"
#include "plugins.h"
#include "fs_leaf.h"

namespace fs = std::filesystem;

extern OwDevices ow;

// Called from the Plugins constructor, so this must not touch any other
// global object: cross-translation-unit static initialization order is
// unspecified, and a global Plugins instance could be constructed before
// e.g. the global logger is (Coverity CID 651404, GLOBAL_INIT_ORDER).
// The resolved exec_path still gets logged safely, every time a plugin is
// actually loaded, via plugin_init()'s own logging below.
int Plugins::init()
{
	char buffer[PATH_MAX];
	ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
	if (length == -1)
		return -1;
	buffer[length] = '\0';
	exec_path = std::filesystem::path(buffer).parent_path();

	return 0;
}

std::filesystem::path Plugins::find_lib(const string& name) const
{
	std::filesystem::path f;

	f = exec_path / std::filesystem::path(std::string("lib") + name + ".so");
	if (fs::exists(f))
		return f;
	f = "/opt/lib/in10dfs" / std::filesystem::path(std::string("lib") + name + ".so");
	if (fs::exists(f))
		return f;

	return std::filesystem::path();
}

size_t Plugins::count()
{
	std::lock_guard<std::recursive_mutex> lock(mtx);

	return plugins.size();
}

std::vector<string> Plugins::names()
{
	std::lock_guard<std::recursive_mutex> lock(mtx);
	std::vector<string> list;

	for (auto plugin_ptr : plugins)
		list.push_back(plugin_ptr->name);

	return list;
}

json Plugins::read_config(Plugin* plugin_ptr)
{
	try {
		return plugin_ptr->config_get();
	}
	catch (const std::exception& e) {
		logger.error(std::format("plugin {} config_get failed: {}",
			plugin_ptr->name, e.what()));
	}
	catch (...) {
		logger.error(std::format("plugin {} config_get failed", plugin_ptr->name));
	}

	return json::object();
}

void Plugins::apply_config(Plugin* plugin_ptr, const json& cfg)
{
	try {
		plugin_ptr->config_set(cfg);
	}
	catch (const std::exception& e) {
		logger.error(std::format("plugin {} config_set failed: {}",
			plugin_ptr->name, e.what()));
	}
	catch (...) {
		logger.error(std::format("plugin {} config_set failed", plugin_ptr->name));
	}
}

json Plugins::config_of(const string& name)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);

	for (auto plugin_ptr : plugins)
		if (plugin_ptr->name == name)
			return read_config(plugin_ptr);

	return json();
}

/* Removes a temporary library copy, if there is one. Used on the load
   failure paths so a rejected plugin does not leave a file in /tmp. */
static void drop_tmp(const std::filesystem::path& p)
{
	std::error_code ec;

	if (!p.empty())
		fs::remove(p, ec);
}

/* Loads lib<name>.so and registers the plugin instance.
 *
 * The library is always dlopen()ed from a private copy, never in place.
 * That serves two purposes, and both are needed:
 *
 *  - reload: dlopen() keys its cache on the path, so re-opening the same
 *    path can hand back the code that is still mapped instead of what is
 *    now on disk. A unique path forces a fresh mapping.
 *  - a live mapping must not be rewritten underneath the process.
 *    Deploying (build.sh scp's the .so over the installed one) truncates
 *    and rewrites the file in place, and any page the loader has not
 *    faulted in yet then comes from the new file. Loading in place was
 *    tried and crashes inside dlsym() once the original is replaced.
 *
 * Downside: this needs /tmp to be writable and executable. */
Plugin* Plugins::plugin_init(const string& name)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);
	std::filesystem::path f;
	Plugin* instance;
	void* handle;
	/* the temporary copy, if one was made: that is the only file this
	   owns and the only one unload() may delete */
	std::filesystem::path tmp_path;

	f = find_lib(name);
	if (f.empty())
		return nullptr;
	/* remember what we loaded so reload() can tell whether the library
	   on disk has been replaced since */
	hashes[name] = file_hash(f);

	try {
		std::string timestamp = std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(
		std::chrono::high_resolution_clock::now().time_since_epoch()).count());

		tmp_path = "/tmp/lib" + name + "." + timestamp + ".so";
		logger.info(std::format("trying to load plugin {} {} -> {} ...",
			name,
			f.string(),
			tmp_path.string()));
		// Duplicate the newly compiled binary file to the shadow path
		fs::copy_file(f, tmp_path, fs::copy_options::overwrite_existing);

		handle = dlopen(tmp_path.c_str(), RTLD_LAZY | RTLD_LOCAL);
		if (!handle) {
			//std::cerr << "Cannot load library: " << dlerror() << std::endl;
			logger.error(std::format("Cannot load library {}: {}", name, dlerror()));
			drop_tmp(tmp_path);
			return nullptr;
		}
		// Load the symbols (the factory functions)
		create_t create_plugin = (create_t) dlsym(handle, "create_plugin");
		destroy_t destroy_plugin = (destroy_t) dlsym(handle, "destroy_plugin");

		if (!create_plugin || !destroy_plugin) {
			logger.error(std::format("Cannot load symbols for plugin {}: {}", name, dlerror()));
			dlclose(handle);
			drop_tmp(tmp_path);
			return nullptr;
		}
		instance = create_plugin();
		instance->name = name;
		instance->handle = handle;
		instance->lib_path = tmp_path;
		instance->files = this;

		instance->init(&logger, static_cast<IDevices*>(&ow));
	}
	catch (const std::exception& e) {
		logger.error(std::format("Failed to load plugin {}: {}", name, e.what()));
		drop_tmp(tmp_path);
		return nullptr;
	}
	logger.info(std::format("loaded plugin {}...", instance->name));
	plugins.push_back(instance);
	return instance;
}

/* Tears one plugin down. The caller owns removing it from the plugins
   vector; this only releases the instance, the library and the shadow
   copy. exit() runs inside the plugin, so it is guarded like action(). */
void Plugins::unload(Plugin* plugin_ptr)
{
	// remember the lib path before destroying the plugin instance
	std::filesystem::path lib_path = plugin_ptr->lib_path;

	logger.info(std::format("Cleaning up plugin {}...", plugin_ptr->name));
	try {
		plugin_ptr->exit();
	}
	catch (const std::exception& e) {
		logger.error(std::format("plugin {} exit failed: {}", plugin_ptr->name, e.what()));
	}
	catch (...) {
		logger.error(std::format("plugin {} exit failed", plugin_ptr->name));
	}
	// whatever exit() left, nothing may reach the instance any more
	files_drop(plugin_ptr);
	if (plugin_ptr->handle) {
		void* handle = plugin_ptr->handle;
		destroy_t destroy_plugin = (destroy_t) dlsym(handle, "destroy_plugin");
		destroy_plugin(plugin_ptr);
		logger.info(std::format("destroying plugin..."));
		dlclose(handle);
	}
	logger.info("destroyed plugin");
	try {
		if (fs::exists(lib_path))
			fs::remove(lib_path);
		logger.info("deleted tmp file");
	} catch (const fs::filesystem_error& e) {
		std::cerr << "Failed to clean up old temp files: " << e.what() << std::endl;
	}
}

int Plugins::cleanup()
{
	std::lock_guard<std::recursive_mutex> lock(mtx);

	for (auto plugin_ptr : plugins)
		unload(plugin_ptr);
	plugins.clear();
	hashes.clear();
	seen.clear();

	return 0;
}

/* Loads a plugin that is not loaded yet. Returns 0 on success, -1 when
   the library is missing or failed to load, 1 when it was already
   there (nothing to do). */
json Plugins::options_of(const string& name)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);

	for (auto plugin_ptr : plugins)
		if (plugin_ptr->name == name) {
			try {
				return plugin_ptr->options_get();
			}
			catch (const std::exception& e) {
				logger.error(std::format("plugin {} options failed: {}", name, e.what()));
			}
			catch (...) {
				logger.error(std::format("plugin {} options failed", name));
			}
			return json::object();
		}

	return json();
}

json Plugins::schema_of(const string& name)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);

	for (auto plugin_ptr : plugins)
		if (plugin_ptr->name == name) {
			try {
				json s = plugin_ptr->options_schema();
				return s.is_object() ? s : json();
			}
			catch (...) {
				logger.error(std::format("plugin {} schema failed", name));
			}
			return json();
		}
	return json();
}

static bool schema_leaf(const json& n)
{
	return n.is_object() && (n.contains("default") || n.contains("type"));
}

json Plugins::schema_defaults(const json& schema)
{
	json out = json::object();

	if (!schema.is_object())
		return out;
	for (const auto& [k, v] : schema.items()) {
		if (schema_leaf(v)) {
			if (v.contains("default"))
				out[k] = v["default"];
		} else if (v.is_object()) {
			out[k] = schema_defaults(v);
		}
	}
	return out;
}

/* what is set over the defaults: objects merged, anything else as set */
static void overlay(json& base, const json& set)
{
	if (!base.is_object() || !set.is_object()) {
		base = set;
		return;
	}
	for (const auto& [k, v] : set.items()) {
		if (base.contains(k) && base[k].is_object() && v.is_object())
			overlay(base[k], v);
		else
			base[k] = v;
	}
}

json Plugins::view_of(const string& name)
{
	json opts = options_of(name);
	if (opts.is_null())
		return opts;
	json view = schema_defaults(schema_of(name));
	overlay(view, opts);
	return view;
}

/* --- the settings page --- */

/* the daemon's own settings, below settings/ */
static const json& daemon_schema()
{
	static const json s = {
		{ "log", { { "default", 6 }, { "type", "number" }, { "min", 0 }, { "max", 8 },
			{ "doc", "log level: 3 errors, 4 warnings, 5 events, 6 info, 7 debug, 8 verbose" } } },
		{ "poll", { { "default", 0 }, { "type", "number" }, { "min", 0 }, { "max", 255 },
			{ "doc", "seconds between polls of the devices without a poll of their own, 0 none" } } },
		{ "save_interval", { { "default", 0 }, { "type", "number" }, { "min", 0 }, { "max", 86400 },
			{ "unit", "s" }, { "doc", "save the config every that many seconds, 0 only at the end" } } },
	};
	return s;
}

json Plugins::settings_all()
{
	json out = json::array();
	json d = json::object();
	for (const auto& [k, v] : daemon_schema().items()) {
		char buf[64];
		int n = fsLeaf.read("settings/" + k, buf, sizeof(buf) - 1, false);
		if (n > 0) {
			json val = json::parse(string(buf, (size_t)n), nullptr, false);
			d[k] = val.is_discarded() ? json(string(buf, (size_t)n)) : val;
		}
	}
	out.push_back({ { "name", "in10dfs" }, { "schema", daemon_schema() }, { "options", d } });
	for (const auto& name : names()) {
		json opts = options_of(name);
		if (opts.is_null())
			continue;
		out.push_back({ { "name", name }, { "schema", schema_of(name) }, { "options", opts } });
	}
	return out;
}

int Plugins::setting_write(const string& plugin, const std::vector<string>& path, const string& text)
{
	if (plugin == "in10dfs") {
		if (path.size() != 1 || !daemon_schema().contains(path[0]))
			return -ENOENT;
		int r = fsLeaf.write("settings/" + path[0], text.data(), text.size());
		return r < 0 ? r : 0;
	}
	return option_set(plugin, path, text, false);
}

int Plugins::option_set(const string& name, const std::vector<string>& path,
	const string& text, bool create)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);
	Plugin* plugin_ptr = nullptr;

	for (auto p : plugins)
		if (p->name == name)
			plugin_ptr = p;
	if (plugin_ptr == nullptr)
		return -ENOENT;
	/* the newline a shell redirect adds */
	string t = text;
	while (!t.empty() && (t.back() == '\n' || t.back() == '\r'))
		t.pop_back();
	try {
		/* a string stays one, "21941470" must not become a number */
		const json* cur = nullptr;
		json opts = plugin_ptr->options_get();
		{
			// a setting not set yet: its default tells the type
			json s = plugin_ptr->options_schema();
			json view = schema_defaults(s);
			overlay(view, opts);
			opts = std::move(view);
		}
		cur = &opts;
		for (const auto& k : path) {
			if (!cur->is_object() || !cur->contains(k)) {
				cur = nullptr;
				break;
			}
			cur = &(*cur)[k];
		}
		json value;
		if (create) {
			/* empty until the value is written next, which then
			   decides its type */
			value = json(nullptr);
		} else if (cur != nullptr && cur->is_string()) {
			/* a string stays one, but a list or an object written
			   as JSON is meant as that, not as text */
			value = t;
			if (!t.empty() && (t[0] == '[' || t[0] == '{')) {
				json v = json::parse(t, nullptr, false);
				if (!v.is_discarded())
					value = std::move(v);
			}
		} else {
			value = json::parse(t, nullptr, false);
			if (value.is_discarded())
				value = t;
		}
		return plugin_ptr->option_set(path, value, create);
	}
	catch (const std::exception& e) {
		logger.warn(std::format("plugin {} setting refused: {}", name, e.what()));
	}
	catch (...) {
		logger.warn(std::format("plugin {} setting refused", name));
	}
	return -EINVAL;
}

int Plugins::option_remove(const string& name, const std::vector<string>& path)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);

	for (auto p : plugins) {
		if (p->name != name)
			continue;
		try {
			return p->option_remove(path);
		}
		catch (...) {
			logger.warn(std::format("plugin {} remove refused", name));
		}
		return -EINVAL;
	}
	return -ENOENT;
}

int Plugins::config_replace(const string& name, const string& text)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);
	json j = json::parse(text, nullptr, false);

	if (!j.is_object())
		return -EINVAL;
	for (auto p : plugins) {
		if (p->name != name)
			continue;
		logger.info(std::format("plugin {}: new config", name));
		apply_config(p, j);
		return 0;
	}
	return -ENOENT;
}

int Plugins::add(const string& name)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);

	for (auto plugin_ptr : plugins)
		if (plugin_ptr->name == name)
			return 1;
	Plugin* p = plugin_init(name);
	if (p == nullptr)
		return -1;
	catch_up(p);

	return 0;
}

/* Unloads a single plugin by name. Returns 0 when it was unloaded, -1
   when no such plugin is loaded. */
int Plugins::remove(string name)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);

	for (auto it = plugins.begin(); it != plugins.end(); ++it) {
		if ((*it)->name != name)
			continue;
		unload(*it);
		plugins.erase(it);
		hashes.erase(name);
		return 0;
	}

	return -1;
}

/* Reloads plugins whose library on disk differs from the one that was
   loaded, carrying their config across. Plugins that did not change
   just get their config re-applied, which is what makes the scripting
   plugin pick up an edited script. Returns the number reloaded. */
int Plugins::reload(const string& only)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);
	std::vector<std::pair<string, json>> changed;
	int cnt = 0;

	for (auto plugin_ptr : plugins) {
		const string& name = plugin_ptr->name;

		if (!only.empty() && name != only)
			continue;
		uint64_t now = file_hash(find_lib(name));

		if (now != 0 && now != hashes[name]) {
			logger.info(std::format("plugin {} changed on disk, reloading", name));
			// keep its config so the reloaded instance starts up the same
			changed.push_back({ name, read_config(plugin_ptr) });
			continue;
		}
		/* unchanged library: hand the config back so a plugin that
		   reads external files (a script, a table) can re-read them */
		apply_config(plugin_ptr, read_config(plugin_ptr));
	}

	for (const auto& [name, cfg] : changed) {
		// cannot fail: the name came from the plugins vector above and
		// the lock has been held ever since, so it is still in there
		remove(name);
		Plugin* p = plugin_init(name);
		if (p == nullptr) {
			logger.error(std::format("plugin {} failed to reload", name));
			continue;
		}
		apply_config(p, cfg);
		catch_up(p);
		cnt++;
	}

	return cnt;
}

int Plugins::load(json j)
{
	int i = 0;
	bool skip;
	for (auto& [pluginName, pluginConfig] : j.items()) {
		skip = false;
		for (auto plugin_ptr : plugins) {
			if (plugin_ptr->name == pluginName) {
				logger.debug(std::format("plugin {} already loaded", pluginName));
				skip = true;
				break;
			}
		}
		if (skip)
			continue;
		logger.debug(std::format("loading #{} plugin {}",i++, pluginName));
		auto p = plugin_init(pluginName);
		if (p) {
			apply_config(p, pluginConfig);
			catch_up(p);
		}
	}
	logger.debug(std::format("loaded {} plugins", plugins.size()));
	return 0;
}

json Plugins::save()
{
	int i = 0;
	json j = json::object();
	for (auto plugin_ptr : plugins) {
		j[plugin_ptr->name.c_str()] = read_config(plugin_ptr);
		logger.debug(std::format("saving #{} plugin {}", ++i, plugin_ptr->name));
	}

	return j;
}

void Plugins::event_push(const string& line, bool logged)
{
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count();
	std::lock_guard<std::mutex> lk(events_mtx);
	if (events_queue.size() >= EVENTS_MAX) {
		events_queue.pop_front();
		events_dropped++;
	}
	events_queue.push_back({ line, (int64_t)ms, logged });
}

size_t Plugins::events_deliver()
{
	std::deque<QueuedEvent> q;
	{
		std::lock_guard<std::mutex> lk(events_mtx);
		q.swap(events_queue);
	}
	for (const auto& e : q) {
		json d{ { "line", e.line }, { "kind", e.line.substr(0, e.line.find(' ')) },
			{ "ts", e.ts }, { "logged", e.logged } };
		action(ACT_EVENT, 0, &d);
	}
	return q.size();
}

int Plugins::action(int code, int val, const json* data)
{
	/* the list must not change underneath, and a plugin must not be
	   unloaded while it runs: add/remove/reload come from FUSE threads,
	   actions from the poll worker too. Recursive, a plugin calling back
	   into the daemon (and so into here) on the same thread is fine. */
	std::lock_guard<std::recursive_mutex> lock(mtx);
	int ret;
	ActionEvent ev{ code, val, data };

	ret = 0;
	for (auto plugin_ptr : plugins)
		ret += call_action(plugin_ptr, ev);
	// after sending it, a plugin loading meanwhile must not get it twice
	if ((code == ACT_INITIALIZED || code == ACT_READY) &&
			std::find(seen.begin(), seen.end(), code) == seen.end())
		seen.push_back(code);
	return ret;
}

int Plugins::call_action(Plugin* plugin_ptr, const ActionEvent& ev)
{
	// A plugin must never be able to take the daemon down. Nothing up
	// the call chain (alarm handling, the poll loop, FUSE read/write)
	// catches anything, so an exception escaping here would reach no
	// handler at all and terminate the process - e.g. a json type_error
	// from a mistyped value() default. Log it and carry on with the
	// remaining plugins.
	try {
		return plugin_ptr->action(ev);
	}
	catch (const std::exception& e) {
		logger.error(std::format("plugin {} action {} failed: {}",
			plugin_ptr->name, ev.code, e.what()));
	}
	catch (...) {
		logger.error(std::format("plugin {} action {} failed with an unknown exception",
			plugin_ptr->name, ev.code));
	}
	return 0;
}

void Plugins::catch_up(Plugin* plugin_ptr)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);

	for (int code : seen)
		call_action(plugin_ptr, ActionEvent{ code, 0, nullptr });
}

/* "a/b/c": no empty parts (so no leading, trailing or double '/') and
   none that is "." or ".." */
static bool valid_path(const string& path)
{
	size_t start = 0;

	if (path.empty())
		return false;
	while (true) {
		size_t end = path.find('/', start);
		string part = path.substr(start, end == string::npos ? string::npos : end - start);
		if (part.empty() || part == "." || part == "..")
			return false;
		if (end == string::npos)
			return true;
		start = end + 1;
	}
}

/* whether path lies below dir, "a/b" below "a" */
static bool is_below(const string& path, const string& dir)
{
	return path.size() > dir.size() && path.compare(0, dir.size(), dir) == 0
		&& path[dir.size()] == '/';
}

bool Plugins::file_add(Plugin* owner, const string& path, int size)
{
	const string who = owner ? owner->name : string("?");

	if (owner == nullptr || size < 1 || !valid_path(path)) {
		logger.warn(std::format("plugin {}: invalid file '{}' ({})", who, path, size));
		return false;
	}
	// not under files_mtx: it looks at the daemon's own entries
	if (fs_builtin_taken(path)) {
		logger.warn(std::format("plugin {}: file '{}' is taken by the daemon", who, path));
		return false;
	}
	std::lock_guard<std::mutex> lock(files_mtx);
	auto it = files.find(path);
	if (it != files.end()) {
		if (it->second.owner != owner) {
			logger.warn(std::format("plugin {}: file '{}' is taken by plugin {}",
				who, path, it->second.owner->name));
			return false;
		}
		it->second.size = size;
		return true;
	}
	// a file where another one needs a directory, or the other way round
	for (const auto& [p, f] : files) {
		if (is_below(p, path) || is_below(path, p)) {
			logger.warn(std::format("plugin {}: file '{}' clashes with '{}' of plugin {}",
				who, path, p, f.owner->name));
			return false;
		}
	}
	files[path] = PluginFile{ owner, size };
	logger.verbose(std::format("plugin {}: added file {}", who, path));
	return true;
}

bool Plugins::file_remove(Plugin* owner, const string& path)
{
	std::lock_guard<std::mutex> lock(files_mtx);
	auto it = files.find(path);

	if (it == files.end() || it->second.owner != owner)
		return false;
	files.erase(it);
	return true;
}

void Plugins::files_drop(Plugin* owner)
{
	std::lock_guard<std::mutex> lock(files_mtx);

	std::erase_if(files, [owner](const auto& f) { return f.second.owner == owner; });
}

int Plugins::file_attr(const string& path)
{
	std::lock_guard<std::mutex> lock(files_mtx);
	auto it = files.find(path);

	if (it != files.end())
		return it->second.size;
	for (const auto& f : files)
		if (is_below(f.first, path))
			return 0;
	return -ENOENT;
}

std::vector<string> Plugins::file_dir(const string& dir)
{
	std::lock_guard<std::mutex> lock(files_mtx);
	std::set<string> names;

	for (const auto& f : files) {
		string rest;
		if (dir.empty())
			rest = f.first;
		else if (is_below(f.first, dir))
			rest = f.first.substr(dir.size() + 1);
		else
			continue;
		names.insert(rest.substr(0, rest.find('/')));
	}
	return std::vector<string>(names.begin(), names.end());
}

/* Both under mtx, like action(): the plugin must not be unloaded while
   it runs, and it is guarded the same against throwing. */
std::vector<string> Plugins::file_list(const string& prefix)
{
	std::vector<string> out;
	std::lock_guard<std::mutex> lock(files_mtx);

	// a std::map: in order already
	for (auto it = files.lower_bound(prefix); it != files.end() &&
	     it->first.compare(0, prefix.size(), prefix) == 0; ++it)
		out.push_back(it->first);
	return out;
}

int Plugins::file_read(const string& path, char* buf, size_t size)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);
	Plugin* owner = nullptr;

	{
		std::lock_guard<std::mutex> lk(files_mtx);
		auto it = files.find(path);
		if (it != files.end())
			owner = it->second.owner;
	}
	if (owner == nullptr)
		return -ENOENT;
	try {
		int r = owner->fs_read(path, buf, size);
		// whatever the plugin claims, no more than the buffer holds
		return r > (int)size ? (int)size : r;
	}
	catch (const std::exception& e) {
		logger.error(std::format("plugin {} read of {} failed: {}", owner->name, path, e.what()));
	}
	catch (...) {
		logger.error(std::format("plugin {} read of {} failed", owner->name, path));
	}
	return -EIO;
}

int Plugins::file_write(const string& path, const char* buf, size_t size)
{
	std::lock_guard<std::recursive_mutex> lock(mtx);
	Plugin* owner = nullptr;

	{
		std::lock_guard<std::mutex> lk(files_mtx);
		auto it = files.find(path);
		if (it != files.end())
			owner = it->second.owner;
	}
	if (owner == nullptr)
		return -ENOENT;
	try {
		return owner->fs_write(path, buf, size);
	}
	catch (const std::exception& e) {
		logger.error(std::format("plugin {} write of {} failed: {}", owner->name, path, e.what()));
	}
	catch (...) {
		logger.error(std::format("plugin {} write of {} failed", owner->name, path));
	}
	return -EIO;
}
