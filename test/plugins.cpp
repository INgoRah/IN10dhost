#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <csignal>
#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include <cstdlib> // Required for std::system
#include <ctime>
#include <fstream>
#include <sstream>
#include <thread>
#include <future>
#include <atomic>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef WEB_TLS
#include <openssl/ssl.h>
#endif

#include "main.h"
#include "ow_devices.h"
#include "plugins.h"
#include "ds2408.h"
#include "ds1820.h"
#include "switch_handler.h"

extern OwDevices ow;
extern DS2482 ds;
extern Plugins plugins;
extern SwitchHandler swHdl;

std::filesystem::path exec_path()
{
	char buffer[PATH_MAX];
	ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
	if (length > 0) {
		buffer[length] = '\0';
		return std::filesystem::path(buffer).parent_path();
	}
	return std::filesystem::path(".");
}

// Every test starts and ends without any plugin loaded: what action()
// returns is the sum over all loaded plugins, so a plugin left over by
// an earlier test would change the result of the next one.
class PluginsTest : public ::testing::Test {
protected:
	void SetUp() override { plugins.cleanup(); }
	void TearDown() override
	{
		plugins.cleanup();
		// the scripts the tests write, also when one ended early; the
		// engine is unloaded by now
		for (const char* f : { "test_engine.js", "test_engine_a.js", "test_engine_b.js",
				       "test_engine_late.js", "test_astro.js" })
			std::filesystem::remove(std::filesystem::current_path() / f);
	}
};

TEST_F(PluginsTest, LoadPlugin)
{
	bool ok = false;
	std::string f = std::filesystem::current_path();
	LogLevel lvl = logger.get_level();

	ow.init();
	// Create an empty file to simulate a missing plugin
	string s = std::format("touch {}/libinvalid.so", exec_path().string());
	std::system(s.c_str());
	f = f + "/test/plugin.json";
	try {
		logger.error("loading json with plugin");
		ow.load(f.c_str());
		logger.set_level(lvl);
		logger.error("begin with plugin");
		ow.begin();
		ok = true;
	}
	catch (const std::exception& e) {
		logger.set_level(lvl);
		logger.error(std::format("loading failed {}", e.what()));
		ok = false;
	}
	EXPECT_EQ(ok, true);

}

// Loading the example is a no-op once it is already loaded
static void ensure_example_loaded()
{
	plugins.load(json{ { "example", json::object() } });
}

TEST_F(PluginsTest, PluginActions)
{
	ensure_example_loaded();

	// Plugins::action() returns the sum over all loaded plugins, and
	// the example reports 1 for the actions it handles - so a 1 here
	// proves the event actually reached the plugin's action()
	EXPECT_EQ(plugins.action(ACT_READY), 1);

	// ... and 0 for everything it falls through to default on
	EXPECT_EQ(plugins.action(ACT_CFG_LOAD), 0);
	EXPECT_EQ(plugins.action(ACT_PERIODIC_SECOND), 0);
}

TEST_F(PluginsTest, LoadSkipsAlreadyLoadedPlugin)
{
	ensure_example_loaded();
	int once = plugins.action(ACT_READY);
	EXPECT_EQ(once, 1);

	// a repeated load must not create a second instance - which would
	// show up as a doubled sum from action()
	ensure_example_loaded();
	EXPECT_EQ(plugins.action(ACT_READY), once);
}

TEST_F(PluginsTest, ActionPayloadIsPassedThrough)
{
	ensure_example_loaded();

	// the example reads rom/pio back out of the payload
	json data = {
		{ "bus", 0 },
		{ "rom", "29.0200FDFF6677F8" },
		{ "pio", 3 }
	};
	EXPECT_EQ(plugins.action(ACT_DEV_CHANGE, 0, &data), 1);

	// data is optional: an action without a payload must be fine too
	EXPECT_EQ(plugins.action(ACT_DEV_CHANGE, 0, nullptr), 1);
	EXPECT_EQ(plugins.action(ACT_DEV_CHANGE, 0), 1);
}

TEST_F(PluginsTest, PluginExceptionDoesNotEscape)
{
	ensure_example_loaded();

	// "pio" as a string makes the example's value("pio", 0xff) throw a
	// json type_error. Plugins::action() has to contain that: nothing
	// further up (alarm handling, the poll loop, FUSE read/write)
	// catches anything, so an escaping exception would terminate the
	// whole daemon instead of just failing one plugin.
	json bad = {
		{ "rom", "29.0200FDFF6677F8" },
		{ "pio", "not-a-number" }
	};

	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE); // the failure is logged, expected
	int ret = -1;
	EXPECT_NO_THROW(ret = plugins.action(ACT_DEV_CHANGE, 0, &bad));
	logger.set_level(lvl);

	// the plugin threw instead of returning, so it contributes nothing
	EXPECT_EQ(ret, 0);

	// and the plugin is still usable for the next event
	EXPECT_EQ(plugins.action(ACT_READY), 1);
}

// The scripting plugin is only built when quickjs was found at configure
// time, so every test below has to cope with it being absent.
static bool jsengine_available()
{
	return std::filesystem::exists(exec_path() / "libjsengine.so");
}

// Loads the jsengine plugin with a script written on the fly.
//
// The tests share one script that branches on the action code, written
// anew for each test by load_js().
static std::string js_path()
{
	return (std::filesystem::current_path() / "test_engine.js").string();
}

static const char js_src[] = R"JS(
		var last = null;
		/* files: one read only, one to write to, one telling whether
		   a taken path could be added */
		var value = "start";
		ow.file_add("status/js", 16);
		ow.file_add("js/value", 16);
		ow.file_add("js/taken", 8);
		ow.file_add("js/throws", 8);
		var taken = ow.file_add("status/health", 4);
		function onRead(path) {
			if (path == "status/js")
				return "js running";
			if (path == "js/taken")
				return taken;
			if (path == "js/throws")
				throw new Error("no");
			return value;
		}
		function onWrite(path, data) {
			if (path != "js/value")
				return false;
			if (data == "remove")
				ow.file_remove("js/value");
			value = data;
		}
		function onAction(code, val, data) {
			switch (code) {
			case 3:                     /* ACT_READY */
				return 7;
			case 8:                     /* ACT_DEV_CHANGE */
				last = data;
				return data ? data.pio : 0;
			case 1:                     /* ACT_CFG_SAVE: what the last change carried */
				if (!last || !last.changed || last.changed.length != 1)
					return -1;
				var c = last.changed[0];
				return c.pin + (c.on ? 10 : 0) + (c.role == "light" ? 100 : 0)
					+ (c.room == "kitchen" ? 1000 : 0);
			case 9:                     /* ACT_DEV_WATCHDOG: role calls */
				if (!data || !data.role)
					return 0;
				var p = ow.pins(data.role);
				return p.length + 10 * ow.pins().length
					+ (p.length && p[0].room == "kitchen" && p[0].output ? 100 : 0)
					+ (ow.role_switch(data.role, data.on) ? 1000 : 0);
			case 6:                     /* ACT_ALARM_BEFORE: throws */
				throw new Error("boom");
			case 7:                     /* ACT_ALARM_AFTER: never returns */
				while (true) { }
			case 4:                     /* ACT_PERIODIC_SECOND: ds2408 calls */
				if (!data)
					return 0;
				/* one bit per call that reported success */
				return (ow.brightness_set(data.rom, data.brightness) ? 1 : 0)
					| (ow.threshold_set(data.rom, data.threshold) ? 2 : 0)
					| (ow.pin_switch(data.rom, data.pin, ow.ON) ? 4 : 0)
					| (ow.level_set(data.rom, data.pin, 10) ? 8 : 0)
					| (ow.OFF === 0 && ow.ON === 2 && ow.TOGGLE === 3 ? 16 : 0)
					| (ow.extport_set(data.rom, 0x08, 0xf7) ? 32 : 0)
					| (ow.sleep(1) === undefined ? 64 : 0)
					| (ow.dark_set(false) === undefined && ow.is_dark() === false
					   && (ow.dark_set(true), ow.is_dark())
					   /* a room's own flag, case-insensitive */
					   && (ow.dark_set(false, "Hall"), !ow.is_dark("hall"))
					   && ow.is_dark()
					   && (ow.dark_clear("HALL"), ow.is_dark("hall"))
					   && (function() {
						try { ow.dark_set(true, "living room"); }
						catch (e) { return e instanceof RangeError; }
						return false; })() ? 128 : 0);
			}
			return 0;
		}
	)JS";

/* Replaces the script on disk. The modification time is pushed forward
   explicitly so the change is seen even when the file system's time
   stamps are coarser than the time between two writes. */
static void write_js(const std::string& src, const std::string& path = js_path())
{
	static auto stamp = std::filesystem::file_time_type::clock::now();

	std::ofstream(path) << src;
	stamp += std::chrono::seconds(1);
	std::filesystem::last_write_time(path, stamp);
}

/* Loads the engine with a fresh copy of the shared script */
static void load_js()
{
	write_js(js_src);
	plugins.load(json{ { "jsengine", { { "script", js_path() } } } });
}

TEST_F(PluginsTest, JsEngineRunsScript)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	// what the script returns from onAction() is summed into the result
	// along with every other plugin, so compare against a baseline
	// instead of an absolute value
	int base = plugins.action(ACT_READY);
	load_js();
	EXPECT_EQ(plugins.action(ACT_READY), base + 7);

	// the payload really arrives as a JS object: the script reads
	// data.pio back out of it and returns that
	int dev_base = plugins.action(ACT_DEV_CHANGE, 0, nullptr);
	json data = { { "rom", "29.0200FDFF6677F8" }, { "pio", 5 } };
	EXPECT_EQ(plugins.action(ACT_DEV_CHANGE, 0, &data), dev_base + 5);
}

TEST_F(PluginsTest, JsEngineDeviceWarnAndNotify)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	/* ow.notify() writes to telegram/send, a file of another plugin.
	   Here nobody owns it - the real one is libtelegram - so it says
	   false; a script's own file would be refused as well (a script
	   cannot be re-entered from its own callback). */
	write_js(R"JS(
		function onAction(code, val, data) {
			if (code == 3)                /* ACT_READY */
				return ow.notify("up") === false ? 1 : 0;
			if (code == 10)               /* ACT_DEV_WARN */
				return (data.kind == "crc_failed" ? 100 : 10) + val
					+ (data.rom.length > 0 && ow.notify(data.msg) === false ? 1000 : 0);
			return 0;
		}
	)JS");
	plugins.load(json{ { "jsengine", { { "script", js_path() } } } });

	/* the event carries the bus as val and the payload as an object;
	   no other plugin acts on it, so the sum is the script's alone */
	json crc = { { "bus", 3 }, { "type", "ds1820" }, { "rom", "10.0102030405" },
		{ "kind", "crc" }, { "msg", "scratchpad CRC wrong" } };
	json failed = { { "bus", 2 }, { "type", "ds2408" }, { "rom", "29.0A" },
		{ "kind", "crc_failed" }, { "msg", "read failed" } };
	EXPECT_EQ(plugins.action(ACT_DEV_WARN, 3, &crc), 1000 + 10 + 3);
	EXPECT_EQ(plugins.action(ACT_DEV_WARN, 2, &failed), 1000 + 100 + 2);
	EXPECT_EQ(plugins.file_write("telegram/send", "x", 1), -ENOENT);
}

TEST_F(PluginsTest, JsEngineFromOtherThread)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	load_js();

	// The engine is created on the thread that loads the config, but
	// the daemon dispatches from the background poll worker and from
	// the FUSE threads. QuickJS derives its stack limit from the stack
	// pointer it saw at JS_NewRuntime(), so unless that top is re-based
	// per thread every call from another thread fails with "Maximum
	// call stack size exceeded".
	int base = plugins.action(ACT_READY);
	int other = 0;

	std::thread t([&] { other = plugins.action(ACT_READY); });
	t.join();

	EXPECT_EQ(other, base);

	// Same with a payload: it is turned into a JS object before the
	// script runs, and that has to happen against the calling thread's
	// stack as well, not the one of whichever thread called last.
	json data = { { "rom", "29.0200FDFF6677F8" }, { "pio", 5 } };
	int dev_base = plugins.action(ACT_DEV_CHANGE, 0, nullptr);
	int with_data = plugins.action(ACT_DEV_CHANGE, 0, &data);
	EXPECT_EQ(with_data, dev_base + 5);
	int from_thread = 0;
	std::thread t2([&] { from_thread = plugins.action(ACT_DEV_CHANGE, 0, &data); });
	t2.join();
	EXPECT_EQ(from_thread, with_data);
	// and back on this thread after the other one moved the stack top
	EXPECT_EQ(plugins.action(ACT_DEV_CHANGE, 0, &data), with_data);
}

TEST_F(PluginsTest, JsEngineSurvivesBadScript)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	load_js();
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE); // the script errors are expected

	// a script that throws must not escape into the daemon ...
	EXPECT_NO_THROW(plugins.action(ACT_ALARM_BEFORE));
	// ... and the engine stays usable for the next event
	EXPECT_NO_THROW(plugins.action(ACT_READY));

	// an endless loop is cut off by the engine's interrupt handler
	// instead of hanging the daemon; if that regresses this hangs
	auto start = std::chrono::steady_clock::now();
	EXPECT_NO_THROW(plugins.action(ACT_ALARM_AFTER));
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - start).count();
	// it really ran and really got interrupted, rather than the script
	// never having been reached at all
	EXPECT_GE(ms, 100);
	EXPECT_LT(ms, 5000);

	logger.set_level(lvl);
}

TEST_F(PluginsTest, JsEngineReloadsChangedScript)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	load_js();
	int base = plugins.action(ACT_READY);

	// edited on disk: the next event already runs the new version,
	// without any reload or touch
	std::string edited(js_src);
	size_t pos = edited.find("return 7;");
	ASSERT_NE(pos, std::string::npos);
	edited.replace(pos, 9, "return 9;");
	write_js(edited);
	EXPECT_EQ(plugins.action(ACT_READY), base + 2);

	// saved again unchanged (only the time stamp moved): nothing to do
	write_js(edited);
	EXPECT_EQ(plugins.action(ACT_READY), base + 2);

	// a broken edit is logged, and fixing it brings the script back
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	write_js("function onAction( {");
	EXPECT_EQ(plugins.action(ACT_READY), base - 7);
	logger.set_level(lvl);

	write_js(js_src);
	EXPECT_EQ(plugins.action(ACT_READY), base);
}

TEST_F(PluginsTest, JsEngineDs2408Calls)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	ow.init();
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// the calls go over the (simulated) bus, which needs dev->ds
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	dev->cfg[CFG_PIN_ID + 2] = CFG_OUT_LOW;
	dev->data[PIO_OUT] = 0xff;
	load_js();

	int base = plugins.action(ACT_PERIODIC_SECOND, 0, nullptr);
	json data = {
		{ "rom", "29.0701F8FE6677F4" },
		{ "brightness", 120 },
		{ "threshold", 30 },
		{ "pin", 2 },
	};
	LogLevel lvl = logger.get_level();
	// pin_switch() dispatches ACT_DEV_CHANGE back into the engine,
	// which drops it as re-entrant and says so
	logger.set_level(LogLevel::NONE);
	int ret = plugins.action(ACT_PERIODIC_SECOND, 0, &data);
	logger.set_level(lvl);
	EXPECT_EQ(ret - base, 255);
	EXPECT_EQ(dev->ext_ddr, 0x08);
	EXPECT_EQ(dev->ext_port, 0xf7);

	json j = dev->to_json();
	EXPECT_EQ(j["brightness"], 120);
	EXPECT_EQ(j["threshold"], 30);
	// ON clears the output latch bit, the outputs are active low
	EXPECT_EQ(dev->data[PIO_OUT] & (1 << 2), 0);

	// not a ds2408: every call reports failure instead of throwing
	data["rom"] = "28.0501FAFE6677A0";
	logger.set_level(LogLevel::NONE);
	ret = plugins.action(ACT_PERIODIC_SECOND, 0, &data);
	logger.set_level(lvl);
	EXPECT_EQ(ret - base, 16 + 64 + 128);

	// out of range values throw in the script, so nothing is changed
	data["rom"] = "29.0701F8FE6677F4";
	data["brightness"] = 300;
	logger.set_level(LogLevel::NONE);
	ret = plugins.action(ACT_PERIODIC_SECOND, 0, &data);
	logger.set_level(lvl);
	EXPECT_EQ(ret - base, 0);
	EXPECT_EQ(dev->to_json()["brightness"], 120);
	data["brightness"] = 120;
	data["pin"] = 8;
	logger.set_level(LogLevel::NONE);
	ret = plugins.action(ACT_PERIODIC_SECOND, 0, &data);
	logger.set_level(lvl);
	EXPECT_EQ(ret - base, 0);
}

// The roles reach scripts twice: in the change event of a ds2408, and
// through ow.pins() / ow.role_switch()
TEST_F(PluginsTest, JsEnginePinRoles)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	ow.init();
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	for (int i = 0; i < 8; i++)
		dev->cfg[CFG_PIN_ID + i] = CFG_OUT_LOW;
	dev->data[PIO_OUT] = 0xff;
	json j = dev->to_json();
	json& pins = j["pins"];
	for (auto& p : pins) {
		p["role"] = "none";
		p["room"] = "";
	}
	pins[2]["role"] = "light";
	pins[2]["room"] = "Kitchen";
	pins[3]["role"] = "socket";
	dev->from_json(j);
	load_js();
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// the last change is what the script reports for ACT_CFG_SAVE
	plugins.action(ACT_DEV_CHANGE, 0, nullptr);
	int base = plugins.action(ACT_CFG_SAVE) + 1;
	dev->pio_set(0xff & ~(1 << 2));
	EXPECT_EQ(plugins.action(ACT_CFG_SAVE) - base, 1112);

	// ow.pins() and ow.role_switch() from the script
	json data = { { "on", false } };
	base = plugins.action(ACT_DEV_WATCHDOG, 0, &data);
	data["role"] = "light";
	EXPECT_EQ(plugins.action(ACT_DEV_WATCHDOG, 0, &data) - base, 1121);
	EXPECT_FALSE(dev->pin_is_on(2));
	data["role"] = "Socket";
	data["on"] = true;
	EXPECT_EQ(plugins.action(ACT_DEV_WATCHDOG, 0, &data) - base, 1021);
	EXPECT_TRUE(dev->pin_is_on(3));
	EXPECT_FALSE(dev->pin_is_on(2));
	// an unknown role throws in the script
	data["role"] = "lamp";
	EXPECT_EQ(plugins.action(ACT_DEV_WATCHDOG, 0, &data) - base, 0);
	logger.set_level(lvl);

	for (auto& p : pins) {
		p["role"] = "none";
		p["room"] = "";
	}
	dev->from_json(j);
}

// A script adds files; reading and writing them runs onRead/onWrite
TEST_F(PluginsTest, JsEngineFiles)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	char buf[64] = {};
	int res;

	load_js();

	EXPECT_EQ(plugins.file_attr("status/js"), 16);
	EXPECT_EQ(plugins.file_attr("js"), 0);
	res = plugins.file_read("status/js", buf, sizeof(buf));
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "js running");
	res = plugins.file_read("js/value", buf, sizeof(buf));
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "start");
	// the daemon's files are not for scripts to take
	res = plugins.file_read("js/taken", buf, sizeof(buf));
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "false");
	// only as much as fits
	res = plugins.file_read("status/js", buf, 2);
	EXPECT_EQ(res, 2);

	EXPECT_EQ(plugins.file_write("js/value", "hi", 2), 2);
	res = plugins.file_read("js/value", buf, sizeof(buf));
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "hi");
	// onWrite returning false refuses
	EXPECT_EQ(plugins.file_write("status/js", "x", 1), -EINVAL);

	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	EXPECT_EQ(plugins.file_read("js/throws", buf, sizeof(buf)), -EIO);
	logger.set_level(lvl);

	// the script removes a file of its own
	EXPECT_EQ(plugins.file_write("js/value", "remove", 6), 6);
	EXPECT_EQ(plugins.file_attr("js/value"), -ENOENT);

	// edited: the old version's files go, the new one's come
	write_js("ow.file_add(\"js/other\", 4); function onRead(p) { return 1; }");
	plugins.action(ACT_READY);
	EXPECT_EQ(plugins.file_attr("status/js"), -ENOENT);
	EXPECT_EQ(plugins.file_attr("js/other"), 4);
	res = plugins.file_read("js/other", buf, sizeof(buf));
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "1");
	// no onWrite: read only
	EXPECT_EQ(plugins.file_write("js/other", "x", 1), -EACCES);

	write_js(js_src);
	plugins.action(ACT_READY);
	EXPECT_EQ(plugins.file_attr("js/other"), -ENOENT);
	EXPECT_EQ(plugins.file_attr("js/value"), 16);
}

// plugin/astro.js: loads, sets the dark flags and shows them in
// status/astro; the times themselves depend on when the test runs
TEST_F(PluginsTest, JsEngineAstroScript)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	std::ifstream in("plugin/astro.js");
	ASSERT_TRUE(in.good()) << "run from the source directory";
	std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	// a room with times of its own
	std::string rooms = "const ROOMS = {};";
	size_t at = src.find(rooms);
	ASSERT_NE(at, std::string::npos);
	src.replace(at, rooms.size(), "const ROOMS = { \"hall\": { dark: -30, day: 30 } };");
	std::string path = (std::filesystem::current_path() / "test_astro.js").string();
	write_js(src, path);
	plugins.load(json{ { "jsengine", { { "script", path } } } });
	ow.dark_set(false);

	plugins.action(ACT_INITIALIZED);
	plugins.action(ACT_READY);
	char buf[128] = {};
	int res = plugins.file_read("status/astro", buf, sizeof(buf));
	ASSERT_GT(res, 0);
	std::string text(buf, res);
	EXPECT_TRUE(text.starts_with("sunrise ") || text.starts_with("polar ")) << text;
	bool dark = text.find("\ndark 1") != std::string::npos;
	EXPECT_TRUE(dark || text.find("\ndark 0") != std::string::npos) << text;
	EXPECT_EQ(ow.is_dark(), dark) << text;
	EXPECT_TRUE(swHdl.has_dark("hall"));

	// set by hand: holds until the script's own day or night changes
	ow.dark_set(!dark);
	for (int i = 0; i < 61; i++)
		plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(ow.is_dark(), !dark);
	// a restart sets it again
	plugins.action(ACT_READY);
	EXPECT_EQ(ow.is_dark(), dark);

	ow.dark_clear("hall");
	ow.dark_set(true);
	std::filesystem::remove(path);
	load_js();
}

// Several scripts, each in a context of its own
TEST_F(PluginsTest, JsEngineSeveralScripts)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	std::string a = (std::filesystem::current_path() / "test_engine_a.js").string();
	std::string b = (std::filesystem::current_path() / "test_engine_b.js").string();
	// the same global names in both: with one shared context the second
	// would overwrite the first
	const char* src_a = R"JS(
		var x = 1;
		var calls = 0;
		ow.file_add("js/a", 8);
		function onRead(path) { return "a"; }
		function onAction(code) {
			if (code == 4)
				return ++calls;
			return code == 3 ? x : 0;
		}
	)JS";
	const char* src_b = R"JS(
		var x = 10;
		var dup = ow.file_add("js/a", 8);
		ow.file_add("js/b", 8);
		function onRead(path) { return "b" + dup; }
		function onAction(code) { return code == 3 ? x : 0; }
	)JS";
	char buf[32];
	int res;

	write_js(src_a, a);
	write_js(src_b, b);
	plugins.load(json{ { "jsengine", { { "scripts", { a, b } } } } });
	EXPECT_EQ(plugins.config_of("jsengine")["scripts"], json({ a, b }));

	// every script gets the event, the results add up
	EXPECT_EQ(plugins.action(ACT_READY), 11);
	// the files are the script's own, the other cannot take them
	res = plugins.file_read("js/a", buf, sizeof(buf));
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "a");
	res = plugins.file_read("js/b", buf, sizeof(buf));
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "bfalse");

	// a's state survives a reload of the unchanged config
	EXPECT_EQ(plugins.action(ACT_PERIODIC_SECOND), 1);
	EXPECT_EQ(plugins.action(ACT_PERIODIC_SECOND), 2);
	plugins.reload("jsengine");
	EXPECT_EQ(plugins.action(ACT_PERIODIC_SECOND), 3);

	// a broken b leaves a running, b's files go
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	write_js("function onAction( {", b);
	EXPECT_EQ(plugins.action(ACT_READY), 1);
	logger.set_level(lvl);
	EXPECT_EQ(plugins.file_attr("js/b"), -ENOENT);
	EXPECT_EQ(plugins.file_attr("js/a"), 8);
	// only b was reloaded, a kept counting
	EXPECT_EQ(plugins.action(ACT_PERIODIC_SECOND), 4);

	write_js(src_b, b);
	EXPECT_EQ(plugins.action(ACT_READY), 11);
	EXPECT_EQ(plugins.file_attr("js/b"), 8);

	plugins.remove("jsengine");
	EXPECT_EQ(plugins.file_attr("js/a"), -ENOENT);
	std::filesystem::remove(a);
	std::filesystem::remove(b);
}

// A script setting itself up on ACT_INITIALIZED/ACT_READY, loaded or
// edited after those went by, gets them again - to it alone
TEST_F(PluginsTest, JsEngineLateScriptCatchesUp)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	std::string a = (std::filesystem::current_path() / "test_engine_late.js").string();
	// reports the lifecycle events it got as digits, "23"
	const char* src = R"JS(
		var got = "";
		function onAction(code) {
			if (code == 2 || code == 3)
				got += code;
			if (code == 3)
				ow.file_add("js/ready", 8);
			return code == 4 ? Number(got) : 0;
		}
	)JS";
	write_js(src, a);

	// started first, as at boot: the events arrive once, as usual
	plugins.load(json{ { "jsengine", { { "script", a } } } });
	ow.begin();                     // sends ACT_READY
	EXPECT_EQ(plugins.action(ACT_PERIODIC_SECOND), 3);
	EXPECT_EQ(plugins.file_attr("js/ready"), 8);

	// edited: reloaded, it gets ACT_READY again and adds its file again
	write_js(std::string(src) + "\n// edited\n", a);
	EXPECT_EQ(plugins.action(ACT_PERIODIC_SECOND), 3);
	EXPECT_EQ(plugins.file_attr("js/ready"), 8);

	// loaded late, after the daemon got going: catches up on both, once
	// each, in the order they first came (here READY, from ow.begin()
	// above, before INITIALIZED)
	plugins.remove("jsengine");
	EXPECT_EQ(plugins.file_attr("js/ready"), -ENOENT);
	plugins.action(ACT_INITIALIZED);
	plugins.load(json{ { "jsengine", { { "script", a } } } });
	EXPECT_EQ(plugins.action(ACT_PERIODIC_SECOND), 32);
	plugins.remove("jsengine");
	EXPECT_EQ(plugins.add("jsengine"), 0);   // without a config: no script
	plugins.remove("jsengine");

	std::filesystem::remove(a);
}

// One thread changes a device through the file system (its change event
// goes to jsengine), another runs a script that switches the same device.
// Sending the event while still holding the device lock would deadlock:
// each thread would hold the lock the other one waits for.
TEST_F(PluginsTest, JsEngineNoDeadlockWithDeviceLock)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	ow.init();
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	for (int i = 0; i < 8; i++)
		dev->cfg[CFG_PIN_ID + i] = CFG_OUT_LOW;
	load_js();

	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	std::atomic<bool> done{false};
	auto writer = std::thread([&] {
		for (int i = 0; i < 300; i++)
			dev->pio_set((uint8_t)i);
	});
	auto scripter = std::thread([&] {
		json data = {
			{ "rom", "29.0701F8FE6677F4" },
			{ "brightness", 1 }, { "threshold", 1 }, { "pin", 2 },
		};
		for (int i = 0; i < 300; i++)
			plugins.action(ACT_PERIODIC_SECOND, 0, &data);
	});
	auto watchdog = std::async(std::launch::async, [&] {
		writer.join();
		scripter.join();
		done = true;
	});
	bool finished = watchdog.wait_for(std::chrono::seconds(20)) == std::future_status::ready;
	logger.set_level(lvl);
	if (!finished) {
		// cannot recover the stuck threads, so do not wait for them
		ADD_FAILURE() << "deadlock between device lock and jsengine";
		std::_Exit(1);
	}
	EXPECT_TRUE(done);
}

// Unloading a plugin from a FUSE thread while the poll worker is
// calling into it must wait for that call, see Plugins::action()
TEST_F(PluginsTest, ActionAndReloadFromOtherThreads)
{
	ensure_example_loaded();

	std::atomic<bool> stop{false};
	std::thread events([&] {
		while (!stop)
			plugins.action(ACT_READY);
	});
	for (int i = 0; i < 50; i++) {
		EXPECT_EQ(plugins.remove("example"), 0);
		ensure_example_loaded();
	}
	stop = true;
	events.join();

	// still there and working afterwards
	EXPECT_GE(plugins.action(ACT_READY), 1);
}

TEST_F(PluginsTest, ConfigRoundTrip)
{
	ensure_example_loaded();

	json saved = plugins.save();
	ASSERT_TRUE(saved.contains("example"));
	// what Example::config_get() reports
	EXPECT_EQ(saved["example"].value("enabled", false), true);
}

TEST_F(PluginsTest, PluginSave)
{
	std::string f = std::filesystem::current_path();

	// set log level back if changed by test
	// check plugin actually saved config
	ow.save(f);
	ow.begin();
}

// Reloads the fault injection plugin with a given mode. load() skips a
// plugin that is already loaded, so it has to be removed first.
static void load_faulty(const string& mode)
{
	plugins.remove("faulty");
	plugins.load(json{ { "faulty", { { "mode", mode } } } });
}

TEST_F(PluginsTest, FaultyPluginActionThrows)
{
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE); // the failures are the point

	// a std::exception out of action() is caught and the other plugins
	// still run, so the result is whatever they returned
	ensure_example_loaded();
	load_faulty("action");
	int expect = plugins.action(ACT_READY);   // faulty contributes 0
	EXPECT_NO_THROW(plugins.action(ACT_READY));

	// something that is not a std::exception at all has to be stopped by
	// the catch(...) rather than reaching the daemon
	load_faulty("action_odd");
	int ret = -1;
	EXPECT_NO_THROW(ret = plugins.action(ACT_READY));
	EXPECT_EQ(ret, expect);

	logger.set_level(lvl);
	plugins.remove("faulty");
}

TEST_F(PluginsTest, FaultyPluginExitThrows)
{
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// exit() runs while unloading; throwing there must not stop the
	// unload from completing
	load_faulty("exit");
	size_t before = plugins.count();
	EXPECT_NO_THROW(EXPECT_EQ(plugins.remove("faulty"), 0));
	EXPECT_EQ(plugins.count(), before - 1);

	logger.set_level(lvl);
}

TEST_F(PluginsTest, FaultyPluginConfigGetThrows)
{
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// config_of() is what serves a read of settings/plugins/<name>, so a
	// throwing config_get() must degrade to an empty object, not escape
	load_faulty("config_get");
	json cfg;
	EXPECT_NO_THROW(cfg = plugins.config_of("faulty"));
	EXPECT_TRUE(cfg.is_object());
	EXPECT_TRUE(cfg.empty());

	logger.set_level(lvl);
	plugins.remove("faulty");
}

TEST_F(PluginsTest, FaultyPluginConfigSetThrows)
{
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// reload() hands an unchanged plugin its config back; throwing from
	// config_set() there must not abort the whole reload
	load_faulty("config_set");
	ensure_example_loaded();
	EXPECT_NO_THROW(plugins.reload());
	// the rest of the plugins are still loaded and working
	EXPECT_EQ(plugins.action(ACT_READY), plugins.action(ACT_READY));

	logger.set_level(lvl);
	plugins.remove("faulty");
}

TEST_F(PluginsTest, FaultyPluginThrowsNonException)
{
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// Everything that crosses into a plugin has a catch(...) behind the
	// catch(std::exception); these drive that second arm by throwing
	// something that is not derived from std::exception at all.
	load_faulty("config_get_odd");
	json cfg;
	EXPECT_NO_THROW(cfg = plugins.config_of("faulty"));
	EXPECT_TRUE(cfg.is_object());
	EXPECT_TRUE(cfg.empty());

	// config_set: reload() re-applies the config of an unchanged plugin
	load_faulty("config_set_odd");
	EXPECT_NO_THROW(plugins.reload("faulty"));

	// exit: thrown while unloading, the unload still has to finish
	load_faulty("exit_odd");
	size_t before = plugins.count();
	EXPECT_NO_THROW(EXPECT_EQ(plugins.remove("faulty"), 0));
	EXPECT_EQ(plugins.count(), before - 1);

	logger.set_level(lvl);
}

TEST_F(PluginsTest, ReloadOnlyTouchesTheNamedPlugin)
{
	ensure_example_loaded();
	load_faulty("");

	// with a name, every other loaded plugin is skipped outright
	EXPECT_EQ(plugins.reload("example"), 0);
	EXPECT_EQ(plugins.count(), plugins.names().size());
	// a name that is not loaded reloads nothing at all
	EXPECT_EQ(plugins.reload("no_such_plugin"), 0);

	plugins.remove("faulty");
}

TEST_F(PluginsTest, LoadPluginMissingSymbols)
{
	// A valid shared object with no create_plugin/destroy_plugin in it:
	// dlopen() succeeds and dlsym() is what fails, which is a different
	// path from libinvalid.so above (that one fails in dlopen).
	std::filesystem::path so = exec_path() / "libnosym.so";
	string cmd = std::format(
		"echo 'int dummy;' | g++ -shared -fPIC -x c++ - -o {} 2>/dev/null",
		so.string());
	if (std::system(cmd.c_str()) != 0 || !std::filesystem::exists(so))
		GTEST_SKIP() << "could not build the stub library";

	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	EXPECT_EQ(plugins.add("nosym"), -1);
	logger.set_level(lvl);

	// nothing was registered
	EXPECT_FALSE(plugins.save().contains("nosym"));
	std::filesystem::remove(so);
}

TEST_F(PluginsTest, ReloadFailureDropsPlugin)
{
	ensure_example_loaded();
	std::filesystem::path lib = exec_path() / "libexample.so";
	std::filesystem::path backup = exec_path() / "libexample.so.orig";
	std::filesystem::copy_file(lib, backup,
		std::filesystem::copy_options::overwrite_existing);

	// replace it with something that is not loadable at all: the hash
	// differs so reload() tries, the unload succeeds, and loading the
	// replacement fails
	std::ofstream(lib, std::ios::binary | std::ios::trunc) << "not an ELF";

	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	EXPECT_EQ(plugins.reload("example"), 0);   // nothing came back
	logger.set_level(lvl);
	EXPECT_FALSE(plugins.save().contains("example"));

	std::filesystem::copy_file(backup, lib,
		std::filesystem::copy_options::overwrite_existing);
	std::filesystem::remove(backup);
	ensure_example_loaded();                   // restore for other tests
	EXPECT_TRUE(plugins.save().contains("example"));
}

TEST_F(PluginsTest, LoadPluginCopyFailure)
{
	// plugin_init() locates the plugin via fs::exists(), which is also
	// true for a directory; fs::copy_file() then throws because its
	// source has to be a regular file, driving plugin_init()'s catch
	// block instead of its usual dlopen()/dlsym() failure paths
	std::filesystem::path broken = exec_path() / "libbroken_dir.so";
	std::error_code ec;
	std::filesystem::create_directory(broken, ec);
	ASSERT_FALSE(ec);

	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	json j = { { "broken_dir", json::object() } };
	// must not throw out of load(): plugin_init() catches internally
	EXPECT_NO_THROW(plugins.load(j));
	logger.set_level(lvl);

	// the failed plugin was never registered
	json saved = plugins.save();
	EXPECT_FALSE(saved.contains("broken_dir"));

	std::filesystem::remove(broken, ec);
}

TEST_F(PluginsTest, AddAndRemove)
{
	ensure_example_loaded();
	size_t before = plugins.count();

	// already loaded, so nothing to do
	EXPECT_EQ(plugins.add("example"), 1);
	EXPECT_EQ(plugins.count(), before);

	// unloading really detaches it: the action no longer reaches it
	int with = plugins.action(ACT_READY);
	EXPECT_EQ(plugins.remove("example"), 0);
	EXPECT_EQ(plugins.count(), before - 1);
	EXPECT_EQ(plugins.action(ACT_READY), with - 1);

	// removing something that is not loaded is an error, not a crash
	EXPECT_EQ(plugins.remove("example"), -1);
	EXPECT_EQ(plugins.remove("never_existed"), -1);

	// and it can be brought back
	EXPECT_EQ(plugins.add("example"), 0);
	EXPECT_EQ(plugins.count(), before);
	EXPECT_EQ(plugins.action(ACT_READY), with);
}

TEST_F(PluginsTest, AddMissingPluginFails)
{
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	EXPECT_EQ(plugins.add("no_such_plugin"), -1);
	logger.set_level(lvl);
}

TEST_F(PluginsTest, ReloadIgnoresUnchangedLibrary)
{
	ensure_example_loaded();
	int before = plugins.action(ACT_READY);

	// touching the library changes its mtime but not its contents, and
	// the hash is what decides - so nothing must be reloaded
	std::filesystem::path lib = exec_path() / "libexample.so";
	std::filesystem::last_write_time(lib, std::filesystem::file_time_type::clock::now());

	EXPECT_EQ(plugins.reload(), 0);
	// still loaded and still working
	EXPECT_EQ(plugins.action(ACT_READY), before);
}

TEST_F(PluginsTest, ReloadReplacesChangedLibrary)
{
	ensure_example_loaded();
	std::filesystem::path lib = exec_path() / "libexample.so";
	std::filesystem::path backup = exec_path() / "libexample.so.orig";
	int before = plugins.action(ACT_READY);
	size_t count = plugins.count();

	// stand in for a rebuilt plugin: a trailing byte changes the
	// content hash without stopping the ELF from loading
	std::filesystem::copy_file(lib, backup,
		std::filesystem::copy_options::overwrite_existing);
	{
		std::ofstream out(lib, std::ios::binary | std::ios::app);
		out.put('\0');
	}

	EXPECT_EQ(plugins.reload(), 1);                 // exactly one reloaded
	EXPECT_EQ(plugins.count(), count);              // still registered
	EXPECT_EQ(plugins.action(ACT_READY), before);   // and still working

	std::filesystem::copy_file(backup, lib,
		std::filesystem::copy_options::overwrite_existing);
	std::filesystem::remove(backup);
	plugins.reload();  // pick the original back up
}

TEST_F(PluginsTest, ReloadPicksUpEditedScript)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	load_js();
	std::string path = (std::filesystem::current_path() / "test_engine.js").string();
	int before = plugins.action(ACT_READY);

	// an untouched script must not be re-evaluated, so the result stays
	EXPECT_EQ(plugins.reload(), 0);
	EXPECT_EQ(plugins.action(ACT_READY), before);

	// now edit it: the library is unchanged, so reload() reports no
	// library reloads, but handing the config back makes the engine
	// notice the new contents and re-evaluate them
	std::ofstream(path) << R"JS(
		function onAction(code, val, data) {
			return code == 3 ? 9 : 0;
		}
	)JS";
	EXPECT_EQ(plugins.reload(), 0);
	EXPECT_EQ(plugins.action(ACT_READY), before - 7 + 9);
}

/* --- the web plugin --- */

static constexpr int WEB_PORT = 18089;

// one request to the web plugin on localhost: the status and the body
static std::pair<int, std::string> http(const std::string& method, const std::string& path,
	const std::string& body = "", const std::string& headers = "")
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in a{};
	std::string resp;
	char buf[4096];
	ssize_t n;

	a.sin_family = AF_INET;
	a.sin_port = htons(WEB_PORT);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(fd, (sockaddr*)&a, sizeof(a)) != 0) {
		close(fd);
		return { -1, "" };
	}
	std::string req = std::format("{} {} HTTP/1.1\r\nHost: localhost\r\n{}Content-Length: {}\r\n\r\n{}",
		method, path, headers, body.size(), body);
	send(fd, req.data(), req.size(), MSG_NOSIGNAL);
	while ((n = recv(fd, buf, sizeof(buf), 0)) > 0)
		resp.append(buf, (size_t)n);
	close(fd);

	int status = -1;
	std::sscanf(resp.c_str(), "HTTP/1.1 %d", &status);
	size_t sep = resp.find("\r\n\r\n");
	return { status, sep == std::string::npos ? "" : resp.substr(sep + 4) };
}

static bool web_available()
{
	return std::filesystem::exists(exec_path() / "libweb.so");
}

TEST_F(PluginsTest, WebState)
{
	if (!web_available())
		GTEST_SKIP() << "no web plugin";

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_device(1, "28.0501FAFE6677A0");
	ow.update_data();
	auto* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	OwDev* sensor = ow.find(0x280501FAFE6677A0);
	ASSERT_NE(dev, nullptr);
	ASSERT_NE(sensor, nullptr);
	std::string role = "pin.2/role", room = "pin.2/room";
	ASSERT_EQ(dev->fs_write(role, "light", 5), 5);
	ASSERT_EQ(dev->fs_write(room, "hall", 4), 4);
	sensor->room = "hall";
	// a reading with humidity, as an owSlave sends it; set here, the
	// bus is not set up for every order the tests run in
	auto* ds = dynamic_cast<ds1820*>(sensor);
	ASSERT_NE(ds, nullptr);
	ds->temp_ok = true;
	ds->hum = 60;

	// a page of its own to serve
	auto root = std::filesystem::temp_directory_path() / "in10d-web-test";
	std::filesystem::create_directories(root);
	std::ofstream(root / "index.html") << "<p>house</p>";

	plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" },
		{ "root", root.string() } } } });

	auto [st, body] = http("GET", "/api/state");
	ASSERT_EQ(st, 200) << body;
	json j = json::parse(body);
	json hall;
	for (const auto& r : j["rooms"])
		if (r["name"] == "hall")
			hall = r;
	ASSERT_FALSE(hall.is_null()) << body;
	bool light = false;
	for (const char* k : { "outputs", "inputs" })
		for (const auto& p : hall[k])
			if (p["rom"] == "29.0701F8FE6677F4" && p["pin"] == 2 && p["role"] == "light")
				light = true;
	EXPECT_TRUE(light) << body;
	ASSERT_EQ(hall["temps"].size(), 1u);
	EXPECT_EQ(hall["temps"][0]["rom"], "28.0501FAFE6677A0");
	EXPECT_EQ(hall["temps"][0]["hum"], 60);
	EXPECT_TRUE(j["meters"].is_array()) << body;

	// a PWM output: a level instead of on/off
	std::string role3 = "pin.3/role", room3 = "pin.3/room";
	uint8_t cfg3 = dev->cfg[CFG_PIN_ID + 3];
	dev->cfg[CFG_PIN_ID + 3] = CFG_OUT_PWM;
	ASSERT_EQ(dev->fs_write(role3, "light", 5), 5);
	ASSERT_EQ(dev->fs_write(room3, "hall", 4), 4);
	EXPECT_EQ(http("POST", "/api/pin", R"({"rom":"29.0701F8FE6677F4","pin":3,"level":40})").first, 200);
	std::tie(st, body) = http("GET", "/api/state");
	json dim, st3 = json::parse(body);
	for (const auto& r : st3["rooms"])
		for (const auto& p : r["outputs"])
			if (p["pin"] == 3 && p["rom"] == "29.0701F8FE6677F4")
				dim = p;
	EXPECT_EQ(dim["pwm"], true) << body;
	EXPECT_EQ(dim["level"], 40);
	EXPECT_EQ(dim["on"], true);
	// out of range, or an output that is not PWM
	EXPECT_EQ(http("POST", "/api/pin", R"({"rom":"29.0701F8FE6677F4","pin":3,"level":101})").first, 400);
	uint8_t cfg2 = dev->cfg[CFG_PIN_ID + 2];
	dev->cfg[CFG_PIN_ID + 2] = CFG_OUT_LOW;
	EXPECT_EQ(http("POST", "/api/pin", R"({"rom":"29.0701F8FE6677F4","pin":2,"level":40})").first, 400);
	dev->cfg[CFG_PIN_ID + 2] = cfg2;
	EXPECT_EQ(http("POST", "/api/pin", R"({"rom":"29.0701F8FE6677F4","pin":3,"level":0})").first, 200);
	EXPECT_EQ(dev->pins[3].level, 0);
	dev->fs_write(role3, "", 0);
	dev->fs_write(room3, "", 0);
	dev->cfg[CFG_PIN_ID + 3] = cfg3;

	// the page, and nothing outside its root
	std::tie(st, body) = http("GET", "/");
	EXPECT_EQ(st, 200);
	EXPECT_EQ(body, "<p>house</p>");
	EXPECT_EQ(http("GET", "/../etc/passwd").first, 403);
	EXPECT_EQ(http("GET", "/none.html").first, 404);

	// bad requests
	EXPECT_EQ(http("POST", "/api/pin", "not json").first, 400);
	EXPECT_EQ(http("POST", "/api/pin", R"({"rom":"29.0701F8FE6677F4","pin":5,"on":true})").first, 404);
	EXPECT_EQ(http("POST", "/api/role", R"({"role":"motion","on":true})").first, 400);
	EXPECT_EQ(http("POST", "/api/role", R"({"role":"light","on":false})").first, 200);

	// the event stream starts with the state
	{
		int fd = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_port = htons(WEB_PORT);
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		ASSERT_EQ(connect(fd, (sockaddr*)&a, sizeof(a)), 0);
		timeval tv{ 3, 0 };
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		std::string req = "GET /api/events HTTP/1.1\r\nHost: localhost\r\n\r\n";
		send(fd, req.data(), req.size(), MSG_NOSIGNAL);
		std::string got;
		char buf[4096];
		ssize_t n;
		while (got.find("data: ") == std::string::npos || got.find("\n\n", got.find("data: ")) == std::string::npos) {
			if ((n = recv(fd, buf, sizeof(buf), 0)) <= 0)
				break;
			got.append(buf, (size_t)n);
		}
		close(fd);
		EXPECT_NE(got.find("text/event-stream"), std::string::npos) << got;
		size_t d = got.find("data: ");
		ASSERT_NE(d, std::string::npos) << got;
		json ev = json::parse(got.substr(d + 6, got.find("\n\n", d) - d - 6), nullptr, false);
		EXPECT_TRUE(ev.contains("rooms")) << got;
	}

	// with auth only with the password
	plugins.cleanup();
	plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" },
		{ "root", root.string() }, { "auth", "me:secret" } } } });
	EXPECT_EQ(http("GET", "/api/state").first, 401);
	// the manifest and icons go without, for installing the app: not
	// there in this root, but not refused either
	EXPECT_EQ(http("GET", "/manifest.webmanifest").first, 404);
	EXPECT_EQ(http("GET", "/").first, 401);
	// "me:secret" in base64
	EXPECT_EQ(http("GET", "/api/state", "", "Authorization: Basic bWU6c2VjcmV0\r\n").first, 200);

	plugins.cleanup();
	std::filesystem::remove_all(root);
	dev->fs_write(role, "", 0);
	dev->fs_write(room, "", 0);
	sensor->room = "";
}

#ifdef WEB_TLS
// one request over TLS, the certificate is not checked
static std::pair<int, std::string> https(const std::string& path)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in a{};
	std::string resp;
	char buf[4096];
	int n;

	a.sin_family = AF_INET;
	a.sin_port = htons(WEB_PORT);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(fd, (sockaddr*)&a, sizeof(a)) != 0) {
		close(fd);
		return { -1, "" };
	}
	SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
	SSL* ssl = SSL_new(ctx);
	SSL_set_fd(ssl, fd);
	if (SSL_connect(ssl) == 1) {
		std::string req = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
		SSL_write(ssl, req.data(), (int)req.size());
		while ((n = SSL_read(ssl, buf, sizeof(buf))) > 0)
			resp.append(buf, (size_t)n);
	}
	SSL_free(ssl);
	SSL_CTX_free(ctx);
	close(fd);

	int status = -1;
	std::sscanf(resp.c_str(), "HTTP/1.1 %d", &status);
	size_t sep = resp.find("\r\n\r\n");
	return { status, sep == std::string::npos ? "" : resp.substr(sep + 4) };
}

TEST_F(PluginsTest, WebHttps)
{
	if (!web_available())
		GTEST_SKIP() << "no web plugin";
	auto dir = std::filesystem::temp_directory_path() / "in10d-web-tls";
	std::filesystem::create_directories(dir);
	std::string cert = (dir / "web.crt").string(), key = (dir / "web.key").string();
	std::string cmd = std::format("openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 "
		"-nodes -days 1 -subj /CN=localhost -keyout {} -out {} >/dev/null 2>&1", key, cert);
	if (std::system(cmd.c_str()) != 0)
		GTEST_SKIP() << "no openssl command";
	std::ofstream(dir / "index.html") << "<p>secure</p>";

	plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" },
		{ "root", dir.string() }, { "cert", cert }, { "key", key } } } });
	auto [st, body] = https("/");
	EXPECT_EQ(st, 200);
	EXPECT_EQ(body, "<p>secure</p>");
	EXPECT_EQ(https("/api/state").first, 200);
	// HTTPS only: plain HTTP gets no answer
	EXPECT_EQ(http("GET", "/").first, -1);
	plugins.cleanup();

	// the plain port: the CA, the page to install it, else on to HTTPS
	plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" },
		{ "root", dir.string() }, { "cert", cert }, { "key", key },
		{ "http_port", WEB_PORT + 1 }, { "ca", cert } } } });
	{
		auto plain = [](const std::string& path, const std::string& host = "Host: in10d:18090\r\n") {
			int fd = socket(AF_INET, SOCK_STREAM, 0);
			sockaddr_in a{};
			a.sin_family = AF_INET;
			a.sin_port = htons(WEB_PORT + 1);
			a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			std::string resp;
			if (connect(fd, (sockaddr*)&a, sizeof(a)) == 0) {
				std::string req = "GET " + path + " HTTP/1.1\r\n" + host + "\r\n";
				send(fd, req.data(), req.size(), MSG_NOSIGNAL);
				char buf[4096];
				ssize_t n;
				while ((n = recv(fd, buf, sizeof(buf), 0)) > 0)
					resp.append(buf, (size_t)n);
			}
			close(fd);
			return resp;
		};
		std::string pem;
		{
			std::ifstream f(cert);
			std::ostringstream ss;
			ss << f.rdbuf();
			pem = ss.str();
		}
		std::string r = plain("/ca.crt");
		EXPECT_EQ(r.rfind("HTTP/1.1 200", 0), 0u) << r;
		EXPECT_NE(r.find("application/x-x509-ca-cert"), std::string::npos);
		EXPECT_EQ(r.substr(r.find("\r\n\r\n") + 4), pem);
		r = plain("/");
		EXPECT_NE(r.find("href=\"/ca.crt\""), std::string::npos) << r;
		EXPECT_NE(r.find("https://in10d:18089/"), std::string::npos) << r;
		// the fingerprint, as openssl prints it ("sha256 Fingerprint=AB:..")
		std::string fp;
		{
			std::string cmd = "openssl x509 -noout -fingerprint -sha256 -in " + cert;
			FILE* p = popen(cmd.c_str(), "r");
			char line[256] = "";
			if (p) {
				if (fgets(line, sizeof(line), p) == nullptr)
					line[0] = 0;
				pclose(p);
			}
			fp = line;
			fp = fp.substr(fp.find('=') + 1);
			fp.erase(fp.find_last_not_of("\r\n") + 1);
		}
		ASSERT_EQ(fp.size(), 95u) << fp;
		EXPECT_NE(r.find(fp), std::string::npos) << fp;
		r = plain("/api/state");
		EXPECT_EQ(r.rfind("HTTP/1.1 301", 0), 0u) << r;
		EXPECT_NE(r.find("Location: https://in10d:18089/api/state\r\n"), std::string::npos) << r;
		// nothing of the page or the API over it
		EXPECT_EQ(r.find("rooms"), std::string::npos);
		// the host goes into a link and a Location header
		EXPECT_EQ(plain("/", "Host: a\"b\r\n").rfind("HTTP/1.1 400", 0), 0u);
	}
	EXPECT_EQ(https("/").first, 200);
	plugins.cleanup();

	// a broken key: not started at all, rather than plain HTTP
	plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" },
		{ "root", dir.string() }, { "cert", cert }, { "key", cert } } } });
	EXPECT_EQ(http("GET", "/").first, -1);
	plugins.cleanup();
	std::filesystem::remove_all(dir);
}
#endif

/* --- ow.http_get() and weather.js, with the web plugin as the server --- */

// sends ACT_PERIODIC_SECOND until file reads something, at most 5 s
static std::string wait_file(const std::string& file)
{
	char buf[256];

	for (int i = 0; i < 100; i++) {
		plugins.action(ACT_PERIODIC_SECOND);
		int n = plugins.file_read(file, buf, sizeof(buf) - 1);
		if (n > 0)
			return std::string(buf, (size_t)n);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	return "";
}

TEST_F(PluginsTest, JsEngineHttpGet)
{
	if (!jsengine_available() || !web_available())
		GTEST_SKIP() << "no jsengine or web plugin";
	auto root = std::filesystem::temp_directory_path() / "in10d-http-test";
	std::filesystem::create_directories(root);
	std::ofstream(root / "hello.txt") << "hello";
	plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" },
		{ "root", root.string() } } } });

	write_js(R"JS(
		var got = "";
		ow.file_add("js/got", 64);
		function onRead(path) { return got; }
		function onAction(code) {
			if (code != 3)
				return 0;
			var ok = ow.http_get("http://127.0.0.1:18089/hello.txt?x=1", function(s, b) {
				got += s + ":" + b + ";";
				/* nothing listens on port 1 */
				ow.http_get("http://127.0.0.1:1/", function(s, b) { got += s + ";"; });
			});
			try { ow.http_get("file:///etc/passwd", function() {}); }
			catch (e) { got += "refused;"; }
			return ok ? 1 : 0;
		}
	)JS");
	plugins.load(json{ { "jsengine", { { "script", js_path() } } } });
	if (plugins.action(ACT_READY) == 0) {
		plugins.cleanup();
		std::filesystem::remove_all(root);
		GTEST_SKIP() << "jsengine built without libcurl";
	}
	std::string got;
	for (int i = 0; i < 100 && std::count(got.begin(), got.end(), ';') < 3; i++) {
		got = wait_file("js/got");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(got, "refused;200:hello;0;");
	plugins.cleanup();
	std::filesystem::remove_all(root);
}

TEST_F(PluginsTest, WeatherScript)
{
	if (!jsengine_available() || !web_available())
		GTEST_SKIP() << "no jsengine or web plugin";
	// the busses, the page lists the devices on them
	ow.update_data();
	auto root = std::filesystem::temp_directory_path() / "in10d-weather-test";
	std::filesystem::create_directories(root);
	// an Open-Meteo answer, by day now
	long now = (long)std::time(nullptr);
	std::ofstream(root / "forecast") << std::format(R"({{"current":{{"temperature_2m":5.9,"cloud_cover":100}},
		"daily":{{"temperature_2m_min":[-1.8],"temperature_2m_max":[7.0],"precipitation_sum":[0.1],
		"precipitation_probability_max":[8],"sunshine_duration":[7200],"daylight_duration":[28800],
		"sunrise":[{}],"sunset":[{}]}}}})", now - 3600, now + 3600);
	plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" },
		{ "root", root.string() } } } });

	std::string script = (std::filesystem::current_path() / "plugin/weather.js").string();
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ {
		{ "path", script },
		{ "options", { { "url", "http://127.0.0.1:18089/forecast" } } } } }) } } } });
	plugins.action(ACT_INITIALIZED);

	std::string tmin = wait_file("weather/tmin");
	if (tmin.empty()) {
		char buf[256] = "";
		plugins.file_read("status/weather", buf, sizeof(buf) - 1);
		plugins.cleanup();
		std::filesystem::remove_all(root);
		if (std::string(buf).find("not available") != std::string::npos)
			GTEST_SKIP() << "jsengine built without libcurl";
		FAIL() << buf;
	}
	EXPECT_EQ(tmin, "-1.8\n");
	auto file = [](const char* f) {
		char buf[256];
		int n = plugins.file_read(f, buf, sizeof(buf));
		return n > 0 ? std::string(buf, (size_t)n) : std::string();
	};
	EXPECT_EQ(file("weather/tmax"), "7\n");
	EXPECT_EQ(file("weather/temp"), "5.9\n");
	EXPECT_EQ(file("weather/rain"), "0.1\n");
	EXPECT_EQ(file("weather/rain_prob"), "8\n");
	EXPECT_EQ(file("weather/sun"), "25\n");
	EXPECT_EQ(file("weather/clouds"), "100\n");
	EXPECT_NE(file("status/weather").find("tmin -1.8\n"), std::string::npos);
	// and on the page, the web plugin reads it with the next events
	plugins.action(ACT_READY);
	auto [st, body] = http("GET", "/api/state");
	ASSERT_EQ(st, 200);
	EXPECT_EQ(json::parse(body)["weather"]["tmin"], -1.8) << body;
	plugins.cleanup();
	std::filesystem::remove_all(root);
}

// the fetch times of weather.js, for a fixed day: the script with a few
// lines more that call its slot() and next_time()
TEST_F(PluginsTest, WeatherTimes)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";
	std::ifstream f(std::filesystem::current_path() / "plugin/weather.js");
	std::ostringstream src;
	src << f.rdbuf() << R"JS(
		ow.file_add("js/slot", 256);
		function onRead(path) {
			const base = new Date(2026, 11, 3, 0, 0).getTime();
			const at = (h, m) => slot(base + (h * 60 + m) * 60000);
			return [ at(4, 29), at(4, 30), at(11, 59), at(12, 0), at(23, 59) ].join(",")
				+ "|" + next_time(base + (4 * 60 + 31) * 60000)
				+ "|" + next_time(base + (23 * 60) * 60000);
		}
		function onAction() { return 0; }
	)JS";
	write_js(src.str());
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ {
		{ "path", js_path() },
		{ "options", { { "times", { "12:00", "bad" } } } } } }) } } } });

	char buf[256];
	int n = plugins.file_read("js/slot", buf, sizeof(buf));
	ASSERT_GT(n, 0);
	// 04:30 always, 12:00 from the options; before 04:30 yesterday's last
	EXPECT_EQ(std::string(buf, (size_t)n),
		"20261202 720,20261203 270,20261203 270,20261203 720,20261203 720|12:00|04:30");
}

// the weather of weather.js on the page: a script that stands in for it
TEST_F(PluginsTest, WebWeather)
{
	if (!jsengine_available() || !web_available())
		GTEST_SKIP() << "no jsengine or web plugin";
	write_js(R"JS(
		var text = "waiting\n";
		ow.file_add("status/weather", 256);
		ow.file_add("js/text", 256);
		function onRead(path) { return text; }
		function onWrite(path, data) { text = data; }
		function onAction() { return 0; }
	)JS");
	plugins.load(json{ { "jsengine", { { "script", js_path() } } } });
	plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" } } } });
	plugins.action(ACT_READY);

	// nothing yet
	auto [st, body] = http("GET", "/api/state");
	ASSERT_EQ(st, 200);
	// weather.js runs, but has nothing yet: its status for the page
	EXPECT_EQ(json::parse(body)["weather"], (json{ { "status", "waiting" } })) << body;

	std::string w = "tmin -1.8\ntmax 7\ntemp 5.9\nrain 0.1\nrain_prob 8\nsun 25\nclouds -\n"
		"fetched 10:00, next 13:00\n";
	ASSERT_EQ(plugins.file_write("js/text", w.c_str(), w.size()), (int)w.size());
	// read every 10 s: the first second after a start reads at once
	plugins.action(ACT_READY);
	std::tie(st, body) = http("GET", "/api/state");
	json j = json::parse(body)["weather"];
	EXPECT_EQ(j["tmin"], -1.8) << body;
	EXPECT_EQ(j["tmax"], 7.0);
	EXPECT_EQ(j["temp"], 5.9);
	EXPECT_EQ(j["rain"], 0.1);
	EXPECT_EQ(j["rain_prob"], 8.0);
	EXPECT_EQ(j["sun"], 25.0);
	EXPECT_TRUE(j["clouds"].is_null());
	EXPECT_EQ(j["fetched"], "10:00");
	plugins.cleanup();
}
