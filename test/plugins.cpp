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
#include <regex>
#include <future>
#include <atomic>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef WEB_TLS
#include <openssl/ssl.h>
#include <openssl/evp.h>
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
	// which delivers it once the handler is done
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
	// a button: not on the page
	std::string role5 = "pin.5/role", room5 = "pin.5/room";
	uint8_t cfg5 = dev->cfg[CFG_PIN_ID + 5];
	dev->cfg[CFG_PIN_ID + 5] = 0x10;
	ASSERT_EQ(dev->fs_write(role5, "button", 6), 6);
	ASSERT_EQ(dev->fs_write(room5, "hall", 4), 4);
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
	for (const char* k : { "outputs", "inputs" })
		for (const auto& p : hall[k])
			EXPECT_NE(p["pin"], 5) << body;
	// an unnamed input is named as its file, sensed.N, not PIO.N
	EXPECT_EQ(dev->pin_info(5).name, "sensed.5");
	ASSERT_EQ(dev->fs_write(role5, "", 0), 0);
	dev->cfg[CFG_PIN_ID + 5] = cfg5;
	ASSERT_EQ(hall["temps"].size(), 1u);
	EXPECT_EQ(hall["temps"][0]["rom"], "28.0501FAFE6677A0");
	EXPECT_EQ(hall["temps"][0]["hum"], 60);
	EXPECT_TRUE(j["meters"].is_array()) << body;
	// each meter tells today's and yesterday's energy, null if unknown
	for (const auto& m : j["meters"]) {
		EXPECT_TRUE(m.contains("today")) << body;
		EXPECT_TRUE(m.contains("yesterday")) << body;
		EXPECT_TRUE(m["yesterday"].is_null() || m["yesterday"].is_number()) << body;
	}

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
	long h0 = now - now % 3600;
	std::ofstream(root / "forecast") << std::format(R"({{"current":{{"temperature_2m":5.9,"cloud_cover":100}},
		"daily":{{"temperature_2m_min":[-1.8],"temperature_2m_max":[7.0],"precipitation_sum":[0.1],
		"precipitation_probability_max":[8],"sunshine_duration":[7200],"daylight_duration":[28800],
		"sunrise":[{}],"sunset":[{}]}},
		"hourly":{{"time":[{},{},{}],"temperature_2m":[-1.04,2.46,3.0],"shortwave_radiation":[0,99.6,null]}}}})",
		now - 3600, now + 3600, h0 - 3600, h0, h0 + 3600);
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
	// the hours from the one now is in, for heating.js
	json hourly = json::parse(file("weather/hourly"), nullptr, false);
	ASSERT_TRUE(hourly.is_object()) << file("weather/hourly");
	EXPECT_EQ(hourly["hours"], json::parse(std::format("[[{},2.5,100],[{},3,null]]", h0, h0 + 3600)));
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

/* --- fritzbox.js, against a box of its own --- */

namespace {
// Answers like a FRITZ!Box on TR-064: tr64desc.xml, the actions behind
// a digest challenge, and the host list. One request per connection.
class FakeBox {
public:
	static constexpr int PORT = 18091;
	std::atomic<int> addon_calls{0}, auth_calls{0};
	// the UPnP status on, as by default
	bool igd = true;
	// the laptop listed as active
	std::atomic<bool> laptop_on{true};
	// WLANConfiguration:1..3, 2.4 GHz, 5 GHz and the guests
	std::atomic<bool> wlan[4] = { false, true, true, true };
	// the band whose next SetEnable the box ignores, 0 none
	std::atomic<int> ignore_set{0};
	std::string last_soap;
	// the MACs woken on LAN
	std::vector<std::string> woken;
	std::mutex m;

	bool start()
	{
		fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		int one = 1;
		if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
			return false;
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_port = htons(PORT);
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (::bind(fd, (sockaddr*)&a, sizeof(a)) != 0 || ::listen(fd, 8) != 0)
			return false;
		th = std::thread([this] { run(); });
		return true;
	}
	~FakeBox()
	{
		stop = true;
		if (fd >= 0)
			::shutdown(fd, SHUT_RDWR);
		if (th.joinable())
			th.join();
		if (fd >= 0)
			::close(fd);
	}

private:
	int fd = -1;
	std::atomic<bool> stop{false};
	std::thread th;

	void run()
	{
		while (!stop) {
			int c = ::accept(fd, nullptr, nullptr);
			if (c < 0)
				return;
			timeval tv{ 2, 0 };
			if (setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0)
				serve(c);
			::close(c);
		}
	}

	static std::string header(const std::string& req, const std::string& name)
	{
		std::string low = req;
		std::transform(low.begin(), low.end(), low.begin(), ::tolower);
		size_t p = low.find("\r\n" + name + ":");
		if (p == std::string::npos)
			return "";
		p += name.size() + 3;
		size_t e = req.find("\r\n", p);
		std::string v = req.substr(p, e - p);
		v.erase(0, v.find_first_not_of(' '));
		return v;
	}

	static void reply(int c, int status, const std::string& body, const std::string& extra = "")
	{
		std::string r = "HTTP/1.1 " + std::to_string(status) + (status == 200 ? " OK" : " Error")
			+ "\r\nContent-Type: text/xml\r\nConnection: close\r\nContent-Length: "
			+ std::to_string(body.size()) + "\r\n" + extra + "\r\n" + body;
		(void)::send(c, r.data(), r.size(), MSG_NOSIGNAL);
	}

	static std::string soap_reply(const std::string& action, const std::string& args)
	{
		return "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
			"<s:Body><u:" + action + "Response xmlns:u=\"x\">" + args + "</u:" + action
			+ "Response></s:Body></s:Envelope>";
	}

	void serve(int c)
	{
		std::string req;
		char buf[4096];
		size_t need = std::string::npos;

		while (need == std::string::npos || req.size() < need) {
			ssize_t n = ::recv(c, buf, sizeof(buf), 0);
			if (n <= 0)
				return;
			req.append(buf, (size_t)n);
			size_t h = req.find("\r\n\r\n");
			if (h != std::string::npos && need == std::string::npos) {
				std::string len = header(req, "content-length");
				need = h + 4 + (len.empty() ? 0 : std::stoul(len));
			}
		}
		std::string path = req.substr(req.find(' ') + 1);
		path = path.substr(0, path.find(' '));

		if (path == "/tr64desc.xml")
			return reply(c, 200, "<root><device><serviceList>"
				"<service><serviceType>urn:dslforum-org:service:WANCommonInterfaceConfig:1</serviceType>"
				"<controlURL>/upnp/control/wancommonifconfig1</controlURL></service>"
				"<service><serviceType>urn:dslforum-org:service:Hosts:1</serviceType>"
				"<controlURL>/upnp/control/hosts</controlURL></service>"
				"<service><serviceType>urn:dslforum-org:service:WLANConfiguration:1</serviceType>"
				"<controlURL>/upnp/control/wlanconfig1</controlURL></service>"
				"<service><serviceType>urn:dslforum-org:service:WLANConfiguration:2</serviceType>"
				"<controlURL>/upnp/control/wlanconfig2</controlURL></service>"
				"<service><serviceType>urn:dslforum-org:service:WLANConfiguration:3</serviceType>"
				"<controlURL>/upnp/control/wlanconfig3</controlURL></service>"
				"</serviceList></device></root>");
		if (path == "/igddesc.xml") {
			if (!igd)
				return reply(c, 404, "");
			return reply(c, 200, "<root><device><serviceList>"
				"<service><serviceType>urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1</serviceType>"
				"<controlURL>/igdupnp/control/WANCommonIFC1</controlURL></service>"
				"</serviceList></device></root>");
		}
		std::string action = header(req, "soapaction");
		// the IGD wants no login, its counters have 64 bits
		if (igd && path == "/igdupnp/control/WANCommonIFC1" &&
		    action.find("#GetAddonInfos") != std::string::npos) {
			// 1 MB down and 100 kB up per poll
			long long k = ++addon_calls;
			return reply(c, 200, soap_reply("GetAddonInfos",
				"<NewByteSendRate>10</NewByteSendRate><NewTotalBytesSent>1</NewTotalBytesSent>"
				"<NewX_AVM_DE_TotalBytesSent64>" + std::to_string(5000000000LL + k * 100000) +
				"</NewX_AVM_DE_TotalBytesSent64><NewX_AVM_DE_TotalBytesReceived64>" +
				std::to_string(9000000000LL + k * 1000000) + "</NewX_AVM_DE_TotalBytesReceived64>"));
		}
		if (path == "/devicehostlist.lua?sid=abc")
			return reply(c, 200, "<List>"
				"<Item><Index>1</Index><IPAddress>198.51.100.20</IPAddress><MACAddress>AA:BB:CC:00:00:01</MACAddress>"
				"<Active>" + std::string(laptop_on ? "1" : "0") + "</Active><HostName>laptop</HostName></Item>"
				"<Item><Index>2</Index><IPAddress>198.51.100.30</IPAddress><MACAddress>AA:BB:CC:00:00:02</MACAddress>"
				"<Active>0</Active><HostName>Phone-Anna</HostName></Item>"
				"<Item><Index>3</Index><IPAddress>198.51.100.5</IPAddress><MACAddress>AA:BB:CC:00:00:03</MACAddress>"
				"<Active>1</Active><HostName>NAS box</HostName></Item>"
				"</List>");
		// the actions want a login, as the box does
		std::string auth = header(req, "authorization");
		if (auth.rfind("Digest ", 0) != 0 || auth.find("username=\"in10d\"") == std::string::npos)
			return reply(c, 401, "", "WWW-Authenticate: Digest realm=\"F!Box SOAP-Auth\", "
				"nonce=\"0123456789ABCDEF\", algorithm=MD5, qop=\"auth\"\r\n");
		auth_calls++;
		{
			std::lock_guard<std::mutex> lk(m);
			last_soap = req.substr(req.find("\r\n\r\n") + 4);
		}
		if (path.rfind("/upnp/control/wlanconfig", 0) == 0) {
			int n = path.back() - '0';
			if (n < 1 || n > 3)
				return reply(c, 404, "");
			if (action.find("#SetEnable") != std::string::npos) {
				std::lock_guard<std::mutex> lk(m);
				int ig = n;
				// this band once: the request is answered, nothing done
				if (!ignore_set.compare_exchange_strong(ig, 0))
					wlan[n] = last_soap.find("<NewEnable>1</NewEnable>") != std::string::npos;
				return reply(c, 200, soap_reply("SetEnable", ""));
			}
			if (action.find("#GetInfo") != std::string::npos)
				return reply(c, 200, soap_reply("GetInfo",
					std::string("<NewEnable>") + (wlan[n] ? "1" : "0") + "</NewEnable>"
					"<NewStatus>Up</NewStatus><NewSSID>home" + std::to_string(n) + "</NewSSID>"));
		}
		// TR-064 has no GetAddonInfos (the box: 401 Invalid Action), its
		// counters wrap at 4 GB
		if (action.find("#GetTotalBytesReceived") != std::string::npos)
			return reply(c, 200, soap_reply("GetTotalBytesReceived",
				"<NewTotalBytesReceived>" + std::to_string((4293500000LL + ++addon_calls * 1000000LL) % 4294967296LL) +
				"</NewTotalBytesReceived>"));
		if (action.find("#GetTotalBytesSent") != std::string::npos)
			return reply(c, 200, soap_reply("GetTotalBytesSent",
				"<NewTotalBytesSent>700</NewTotalBytesSent>"));
		if (action.find("#X_AVM-DE_GetHostListPath") != std::string::npos)
			return reply(c, 200, soap_reply("X_AVM-DE_GetHostListPath",
				"<NewX_AVM-DE_HostListPath>/devicehostlist.lua?sid=abc</NewX_AVM-DE_HostListPath>"));
		if (action.find("#X_AVM-DE_WakeOnLANByMACAddress") != std::string::npos) {
			std::lock_guard<std::mutex> lk(m);
			const std::string tag = "<NewMACAddress>";
			auto b = last_soap.find(tag), e = last_soap.find("</NewMACAddress>");
			if (b == std::string::npos || e == std::string::npos)
				return reply(c, 500, "");
			woken.push_back(last_soap.substr(b + tag.size(), e - b - tag.size()));
			return reply(c, 200, soap_reply("X_AVM-DE_WakeOnLANByMACAddress", ""));
		}
		if (action.find("#GetTotalPacketsReceived") != std::string::npos)
			return reply(c, 200, soap_reply("GetTotalPacketsReceived",
				"<NewTotalPacketsReceived>1234567</NewTotalPacketsReceived>"));
		reply(c, 500, "<s:Envelope><s:Body><s:Fault><detail><UPnPError>"
			"<errorCode>401</errorCode><errorDescription>Invalid Action</errorDescription>"
			"</UPnPError></detail></s:Fault></s:Body></s:Envelope>");
	}
};
}

static std::string read_file(const std::string& file)
{
	char buf[1024];
	int n = plugins.file_read(file, buf, sizeof(buf) - 1);
	return n > 0 ? std::string(buf, (size_t)n) : "";
}

TEST_F(PluginsTest, FritzboxScript)
{
	if (!jsengine_available())
		GTEST_SKIP() << "no jsengine";
	FakeBox box;
	ASSERT_TRUE(box.start());

	std::string script = (std::filesystem::current_path() / "plugin/fritzbox.js").string();
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ {
		{ "path", script },
		{ "options", { { "url", "http://127.0.0.1:" + std::to_string(FakeBox::PORT) },
			{ "user", "in10d" }, { "password", "secret" },
			// 3 s, for a second poll
			{ "interval", 0.05 },
			{ "probe_interval", 0 },
			{ "devices", { "198.51.100.20", "phone-anna", "gone" } } } } } }) } } } });
	plugins.action(ACT_INITIALIZED);

	std::string rx = wait_file("fritzbox/rx_bytes");
	if (rx.empty()) {
		std::string st = read_file("status/fritzbox");
		plugins.cleanup();
		if (st.find("http not available") != std::string::npos)
			GTEST_SKIP() << "jsengine built without libcurl";
		FAIL() << st;
	}
	EXPECT_EQ(rx, "9001000000\n");
	EXPECT_EQ(read_file("fritzbox/tx_bytes"), "5000100000\n");
	// one poll: no rate yet
	EXPECT_EQ(read_file("fritzbox/rx_rate"), "");
	EXPECT_EQ(read_file("fritzbox/rx_avg15"), "");
	EXPECT_GE(box.auth_calls, 1);

	// the devices, by address and by name (case does not matter)
	std::string active;
	for (int i = 0; i < 100 && active != "1\n"; i++) {
		active = wait_file("fritzbox/devices/198.51.100.20/active");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(active, "1\n");
	EXPECT_EQ(read_file("fritzbox/devices/198.51.100.20/name"), "laptop\n");
	EXPECT_EQ(read_file("fritzbox/devices/phone-anna/active"), "0\n");
	EXPECT_EQ(read_file("fritzbox/devices/phone-anna/ip"), "198.51.100.30\n");
	EXPECT_EQ(read_file("fritzbox/devices/phone-anna/mac"), "AA:BB:CC:00:00:02\n");
	// not listed by the box: not online
	EXPECT_EQ(read_file("fritzbox/devices/gone/active"), "0\n");
	// the WLAN, both bands on
	std::string w;
	for (int i = 0; i < 40 && w.empty(); i++)
		w = wait_file("fritzbox/wlan");
	EXPECT_EQ(w, "1\n");
	EXPECT_LT(plugins.file_write("fritzbox/wlan", "maybe", 5), 0);
	// off: both bands, the guests untouched
	EXPECT_EQ(plugins.file_write("fritzbox/wlan", "off\n", 4), 4);
	for (int i = 0; i < 100 && w != "0\n"; i++) {
		w = wait_file("fritzbox/wlan");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(w, "0\n");
	EXPECT_FALSE(box.wlan[1]);
	EXPECT_FALSE(box.wlan[2]);
	EXPECT_TRUE(box.wlan[3]);
	EXPECT_NE(read_file("status/fritzbox").find("wlan 2 off home2\n"), std::string::npos)
		<< read_file("status/fritzbox");
	// one band on by hand on the box: on
	box.wlan[2] = true;
	for (int i = 0; i < 200 && w != "1\n"; i++) {
		w = wait_file("fritzbox/wlan");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(w, "1\n");
	EXPECT_EQ(plugins.file_write("fritzbox/wlan", "1", 1), 1);
	for (int i = 0; i < 100 && !box.wlan[1]; i++) {
		wait_file("fritzbox/wlan");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_TRUE(box.wlan[1]);
	EXPECT_TRUE(box.wlan[2]);

	// all of them online, watched or not
	EXPECT_EQ(read_file("fritzbox/devices/list"),
		"198.51.100.5 AA:BB:CC:00:00:03 NAS box\n"
		"198.51.100.20 AA:BB:CC:00:00:01 laptop\n");
	EXPECT_EQ(read_file("fritzbox/devices/gone/ip"), "");

	// the second poll: rates from the difference, 1 MB in about 3 s
	std::string rate;
	for (int i = 0; i < 100 && rate.empty(); i++)
		rate = wait_file("fritzbox/rx_rate");
	ASSERT_FALSE(rate.empty());
	EXPECT_EQ(box.addon_calls, 2);
	double r = std::stod(rate);
	EXPECT_GT(r, 8000.0 / 4);
	EXPECT_LT(r, 8000.0 / 2);
	// two polls in the 15 minutes: the same
	EXPECT_EQ(read_file("fritzbox/rx_avg15"), rate);
	EXPECT_EQ(read_file("fritzbox/rx_bytes"), "9002000000\n");

	// any action, written as JSON
	std::string call = R"({"service": "urn:dslforum-org:service:WANCommonInterfaceConfig:1",
		"action": "GetTotalPacketsReceived", "params": {}})";
	EXPECT_EQ(plugins.file_write("fritzbox/call", call.c_str(), call.size()), (int)call.size());
	std::string ans;
	for (int i = 0; i < 100; i++) {
		ans = wait_file("fritzbox/call");
		if (ans.find("pending") == std::string::npos)
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	json a = json::parse(ans, nullptr, false);
	EXPECT_EQ(a["status"], 200) << ans;
	EXPECT_EQ(a["NewTotalPacketsReceived"], "1234567") << ans;
	{
		std::string body;
		for (int i = 0; i < 10 && body.find("GetTotalPacketsReceived") == std::string::npos; i++)
			body = box.last_soap;
		EXPECT_NE(body.find("<u:GetTotalPacketsReceived xmlns:u=\"urn:dslforum-org:service:WANCommonInterfaceConfig:1\">"),
			std::string::npos) << body;
	}

	// an unknown action: the box's fault
	call = R"({"service": "urn:dslforum-org:service:Hosts:1", "action": "Nope", "params": {"NewX": "<&>"}})";
	EXPECT_EQ(plugins.file_write("fritzbox/call", call.c_str(), call.size()), (int)call.size());
	for (int i = 0; i < 100; i++) {
		ans = wait_file("fritzbox/call");
		if (ans.find("pending") == std::string::npos)
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_NE(ans.find("\"status\":0"), std::string::npos) << ans;
	EXPECT_NE(ans.find("Invalid Action"), std::string::npos) << ans;
	EXPECT_NE(box.last_soap.find("<NewX>&lt;&amp;&gt;</NewX>"), std::string::npos) << box.last_soap;
	// no JSON, or an action that is no name
	for (std::string bad : { std::string("nope"), std::string(R"({"service": "x", "action": "a b"})") })
		EXPECT_LT(plugins.file_write("fritzbox/call", bad.c_str(), bad.size()), 0) << bad;

	std::string st = read_file("status/fritzbox");
	EXPECT_NE(st.find("rx_bytes 9002000000\n"), std::string::npos) << st;
	EXPECT_NE(st.find("device 198.51.100.20 present box "), std::string::npos) << st;
	EXPECT_NE(st.find("device gone away\n"), std::string::npos) << st;
	EXPECT_NE(st.find("polled "), std::string::npos) << st;

	// the list changed while running: files from the next poll on
	EXPECT_EQ(plugins.option_set("jsengine", { "fritzbox", "options", "devices" },
		R"(["laptop"])"), 0);
	std::string laptop;
	for (int i = 0; i < 100 && laptop.empty(); i++) {
		laptop = wait_file("fritzbox/devices/laptop/ip");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(laptop, "198.51.100.20\n");
	EXPECT_EQ(read_file("fritzbox/devices/laptop/active"), "1\n");
	char b1[8];
	EXPECT_LT(plugins.file_read("fritzbox/devices/phone-anna/active", b1, sizeof(b1)), 0);
	// kept as text by an older daemon: taken as well
	EXPECT_EQ(plugins.option_set("jsengine", { "fritzbox", "options", "devices" },
		"phone-anna"), 0);
	EXPECT_EQ(plugins.options_of("jsengine")["fritzbox"]["options"]["devices"], "phone-anna");
	// the text becomes a list again, written as JSON
	EXPECT_EQ(plugins.option_set("jsengine", { "fritzbox", "options", "devices" },
		"[\"laptop\", \"phone-anna\"]\n"), 0);
	EXPECT_EQ(plugins.options_of("jsengine")["fritzbox"]["options"]["devices"],
		json::array({ "laptop", "phone-anna" }));
	EXPECT_EQ(plugins.option_set("jsengine", { "fritzbox", "options", "devices" },
		"\"laptop phone-anna\""), 0);
	std::string anna;
	for (int i = 0; i < 100 && anna.empty(); i++) {
		anna = wait_file("fritzbox/devices/phone-anna/ip");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(anna, "198.51.100.30\n");
	EXPECT_EQ(read_file("fritzbox/devices/laptop/active"), "1\n");
	plugins.cleanup();
}

// wake on LAN through the box: by the MAC the box lists, or one given
TEST_F(PluginsTest, FritzboxWake)
{
	if (!jsengine_available())
		GTEST_SKIP() << "no jsengine";
	FakeBox box;
	ASSERT_TRUE(box.start());

	std::string script = (std::filesystem::current_path() / "plugin/fritzbox.js").string();
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ {
		{ "path", script },
		{ "options", { { "url", "http://127.0.0.1:" + std::to_string(FakeBox::PORT) },
			{ "user", "in10d" }, { "password", "secret" },
			{ "interval", 0.05 },
			{ "probe_interval", 0 },
			{ "devices", { "198.51.100.20", "phone-anna", "gone" } },
			// case does not matter; "gone" is not listed: its MAC given
			{ "wake", { { "Phone-Anna", "" }, { "gone", "11:22:33:44:55:66" } } } } } } }) } } } });
	plugins.action(ACT_INITIALIZED);

	// the first poll (wait_file waits up to 5 s)
	std::string mac = wait_file("fritzbox/devices/phone-anna/mac");
	for (int i = 0; i < 3 && mac.empty()
	     && read_file("status/fritzbox").find("http not available") == std::string::npos; i++)
		mac = wait_file("fritzbox/devices/phone-anna/mac");
	if (mac.empty()) {
		std::string st = read_file("status/fritzbox");
		plugins.cleanup();
		if (st.find("http not available") != std::string::npos)
			GTEST_SKIP() << "jsengine built without libcurl";
		FAIL() << st;
	}
	EXPECT_EQ(read_file("fritzbox/devices/phone-anna/wake"), "asleep\n");
	// not one to wake: nothing to read, writing refused
	EXPECT_EQ(read_file("fritzbox/devices/198.51.100.20/wake"), "");
	EXPECT_LT(plugins.file_write("fritzbox/devices/198.51.100.20/wake", "1", 1), 0);
	EXPECT_LT(plugins.file_write("fritzbox/devices/phone-anna/wake", "maybe", 5), 0);
	// 0: nothing to do, taken
	EXPECT_EQ(plugins.file_write("fritzbox/devices/phone-anna/wake", "0", 1), 1);

	auto woken = [&box](size_t n) {
		for (int i = 0; i < 100; i++) {
			{
				std::lock_guard<std::mutex> lk(box.m);
				if (box.woken.size() >= n)
					return box.woken;
			}
			plugins.action(ACT_PERIODIC_SECOND);
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		std::lock_guard<std::mutex> lk(box.m);
		return box.woken;
	};
	EXPECT_EQ(plugins.file_write("fritzbox/devices/phone-anna/wake", "1\n", 2), 2);
	EXPECT_EQ(woken(1), std::vector<std::string>({ "AA:BB:CC:00:00:02" }));
	EXPECT_EQ(read_file("fritzbox/devices/phone-anna/wake").rfind("wake sent ", 0), 0u)
		<< read_file("fritzbox/devices/phone-anna/wake");
	EXPECT_EQ(plugins.file_write("fritzbox/devices/gone/wake", "1", 1), 1);
	EXPECT_EQ(woken(2), std::vector<std::string>({ "AA:BB:CC:00:00:02", "11:22:33:44:55:66" }));

	// the Devices card: a switch on the rows of those to wake
	std::string web;
	for (int i = 0; i < 100 && web.find("wake sent") == std::string::npos; i++) {
		plugins.action(ACT_PERIODIC_SECOND);
		char b[16384];
		int n = plugins.file_read("web/fritzbox", b, sizeof(b));
		web = n > 0 ? std::string(b, (size_t)n) : "";
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	json cards = json::parse(web, nullptr, false);
	ASSERT_TRUE(cards.is_array()) << web;
	int switches = 0;
	for (const auto& card : cards)
		if (card.value("title", "") == "Devices")
			for (const auto& r : card["rows"]) {
				if (r.contains("switch")) {
					switches++;
					EXPECT_EQ(r["switch"], "fritzbox/devices/" + r["label"].get<std::string>() + "/wake");
				} else
					EXPECT_EQ(r["label"], "198.51.100.20");
			}
	EXPECT_EQ(switches, 2) << web;
	plugins.cleanup();
}

// the UPnP status switched off on the box: the TR-064 counters of 32 bits
TEST_F(PluginsTest, FritzboxScriptNoIgd)
{
	if (!jsengine_available())
		GTEST_SKIP() << "no jsengine";
	FakeBox box;
	box.igd = false;
	ASSERT_TRUE(box.start());

	std::string script = (std::filesystem::current_path() / "plugin/fritzbox.js").string();
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ {
		{ "path", script },
		{ "options", { { "url", "http://127.0.0.1:" + std::to_string(FakeBox::PORT) },
			{ "user", "in10d" }, { "password", "secret" }, { "interval", 0.05 } } } } }) } } } });
	plugins.action(ACT_INITIALIZED);

	std::string rx = wait_file("fritzbox/rx_bytes");
	if (rx.empty()) {
		std::string st = read_file("status/fritzbox");
		plugins.cleanup();
		if (st.find("http not available") != std::string::npos)
			GTEST_SKIP() << "jsengine built without libcurl";
		FAIL() << st;
	}
	EXPECT_EQ(rx, "4294500000\n");
	EXPECT_EQ(read_file("fritzbox/tx_bytes"), "700\n");
	// the next one has wrapped: still 1 MB more
	std::string rate;
	for (int i = 0; i < 100 && rate.empty(); i++)
		rate = wait_file("fritzbox/rx_rate");
	ASSERT_FALSE(rate.empty());
	EXPECT_EQ(read_file("fritzbox/rx_bytes"), "532704\n");
	double r = std::stod(rate);
	EXPECT_GT(r, 8000.0 / 4);
	EXPECT_LT(r, 8000.0 / 2);
	EXPECT_EQ(read_file("fritzbox/tx_rate"), "0\n");
	// no devices to watch: the list of all is still there
	EXPECT_NE(read_file("fritzbox/devices/list").find(" laptop\n"), std::string::npos);
	EXPECT_EQ(read_file("status/fritzbox").find("error"), std::string::npos);
	plugins.cleanup();
}

// ow.probe(): 127.0.0.1 is there (an ICMP echo, or port 1 refuses),
// 192.0.2.1 (TEST-NET) is not
TEST_F(PluginsTest, JsEngineProbe)
{
	if (!jsengine_available())
		GTEST_SKIP() << "no jsengine";
	write_js(R"JS(
		var got = "";
		ow.file_add("js/got", 128);
		function onRead(path) { return got; }
		function onAction(code) {
			if (code != 3)
				return 0;
			ow.probe("127.0.0.1", [1], function(alive, how) {
				got += "lo:" + alive + ":" + (how == "icmp" || how == "tcp") + ";";
				ow.probe("192.0.2.1", [62078], function(alive, how) {
					got += "far:" + alive + ":" + how + ";";
				});
			});
			try { ow.probe("fritz.box", null, function() {}); }
			catch (e) { got += "name;"; }
			try { ow.probe("127.0.0.1", [70000], function() {}); }
			catch (e) { got += "port;"; }
			return 1;
		}
	)JS");
	plugins.load(json{ { "jsengine", { { "script", js_path() } } } });
	plugins.action(ACT_READY);
	std::string got;
	for (int i = 0; i < 100 && std::count(got.begin(), got.end(), ';') < 4; i++) {
		got = wait_file("js/got");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(got, "name;port;lo:1:true;far:0:;");
	plugins.cleanup();
}

// presence: probes for what the box does not list, and the hold time
TEST_F(PluginsTest, FritzboxPresence)
{
	if (!jsengine_available())
		GTEST_SKIP() << "no jsengine";
	FakeBox box;
	ASSERT_TRUE(box.start());

	std::string script = (std::filesystem::current_path() / "plugin/fritzbox.js").string();
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ {
		{ "path", script },
		{ "options", { { "url", "http://127.0.0.1:" + std::to_string(FakeBox::PORT) },
			{ "user", "in10d" }, { "password", "secret" },
			{ "interval", 0.05 }, { "hold", 0.1 },
			{ "probe_interval", 1 }, { "probe_ports", { 1 } },
			{ "devices", { "laptop", "127.0.0.1" } },
			// 192.0.2.1 is watched for bob without being in devices
			// "LAPTOP" is "laptop" of devices: the box does not care
			{ "users", { { "anna", { "LAPTOP" } }, { "bob", { "192.0.2.1" } } } } } } } }) } } } });
	plugins.action(ACT_INITIALIZED);

	std::string rx = wait_file("fritzbox/rx_bytes");
	if (rx.empty()) {
		std::string st = read_file("status/fritzbox");
		plugins.cleanup();
		if (st.find("http not available") != std::string::npos)
			GTEST_SKIP() << "jsengine built without libcurl";
		FAIL() << st;
	}
	// not on the box: found by a probe
	std::string lo;
	for (int i = 0; i < 100 && lo != "1\n"; i++) {
		lo = wait_file("fritzbox/devices/127.0.0.1/active");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(lo, "1\n");
	std::string via = read_file("fritzbox/devices/127.0.0.1/via");
	EXPECT_TRUE(via == "icmp\n" || via == "tcp\n") << via;
	EXPECT_EQ(read_file("fritzbox/devices/127.0.0.1/ip"), "127.0.0.1\n");
	EXPECT_NE(read_file("fritzbox/devices/list").find("127.0.0.1 - 127.0.0.1\n"), std::string::npos)
		<< read_file("fritzbox/devices/list");
	// nowhere
	EXPECT_EQ(read_file("fritzbox/devices/192.0.2.1/active"), "0\n");
	EXPECT_EQ(read_file("fritzbox/devices/192.0.2.1/seen"), "");
	// on the box
	EXPECT_EQ(read_file("fritzbox/devices/laptop/active"), "1\n");
	EXPECT_EQ(read_file("fritzbox/devices/laptop/via"), "box\n");
	std::string pr = read_file("fritzbox/devices/present");
	EXPECT_NE(pr.find("laptop box "), std::string::npos) << pr;
	EXPECT_NE(pr.find("127.0.0.1 "), std::string::npos) << pr;
	EXPECT_EQ(pr.find("192.0.2.1"), std::string::npos) << pr;
	// the users, and anyone at home
	std::string home;
	for (int i = 0; i < 100 && home != "1\n"; i++) {
		home = wait_file("fritzbox/home");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(home, "1\n");
	EXPECT_EQ(read_file("fritzbox/users/anna/present"), "1\n");
	EXPECT_EQ(read_file("fritzbox/users/bob/present"), "0\n");
	EXPECT_EQ(read_file("fritzbox/users/anna/since").size(), 6u);
	EXPECT_EQ(read_file("fritzbox/users/home"), "anna\n");
	// one device, not two
	char b2[8];
	EXPECT_LT(plugins.file_read("fritzbox/devices/LAPTOP/active", b2, sizeof(b2)), 0);
	EXPECT_EQ(std::count(pr.begin(), pr.end(), '\n'), 2) << pr;
	// the cards for the web page
	{
		char buf[16384];
		int n = plugins.file_read("web/fritzbox", buf, sizeof(buf));
		ASSERT_GT(n, 0);
		json cards = json::parse(std::string(buf, (size_t)n), nullptr, false);
		ASSERT_TRUE(cards.is_array()) << std::string(buf, (size_t)n);
		ASSERT_EQ(cards.size(), 3u);
		EXPECT_EQ(cards[0]["title"], "Network");
		EXPECT_EQ(cards[0]["rows"][0]["label"], "WLAN");
		EXPECT_EQ(cards[0]["rows"][0]["switch"], "fritzbox/wlan");
		EXPECT_EQ(cards[1]["title"], "People");
		EXPECT_EQ(cards[1]["rows"][0]["label"], "anna");
		EXPECT_EQ(cards[1]["rows"][0]["on"], true);
		EXPECT_EQ(cards[2]["title"], "Devices");
		EXPECT_EQ(cards[2]["rows"].size(), 3u);
	}

	// the laptop drops off the box (and its address 198.51.100.20 does
	// not answer here): present for the hold time, 6 s, then away
	box.laptop_on = false;
	std::this_thread::sleep_for(std::chrono::milliseconds(1000));
	EXPECT_EQ(wait_file("fritzbox/devices/laptop/active"), "1\n");
	std::string away;
	int waited = 0;
	for (; waited < 300 && away != "0\n"; waited++) {
		away = wait_file("fritzbox/devices/laptop/active");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(away, "0\n");
	EXPECT_EQ(read_file("fritzbox/devices/present").find("laptop"), std::string::npos);
	// anna gone, nobody else: the house is empty (127.0.0.1 has no user)
	for (int i = 0; i < 40 && read_file("fritzbox/home") != "0\n"; i++)
		wait_file("fritzbox/home");
	EXPECT_EQ(read_file("fritzbox/home"), "0\n");
	EXPECT_EQ(read_file("fritzbox/users/anna/present"), "0\n");
	EXPECT_EQ(read_file("fritzbox/users/home"), "");
	// back on the box: present at the next poll
	box.laptop_on = true;
	std::string back;
	for (int i = 0; i < 200 && back != "1\n"; i++) {
		back = wait_file("fritzbox/devices/laptop/active");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(back, "1\n");
	for (int i = 0; i < 40 && read_file("fritzbox/home") != "1\n"; i++)
		wait_file("fritzbox/home");
	EXPECT_EQ(read_file("fritzbox/home"), "1\n");
	EXPECT_NE(read_file("status/fritzbox").find("user anna home since "), std::string::npos)
		<< read_file("status/fritzbox");
	plugins.cleanup();
}

// a device with a hold of its own (a TV): away soon after its probes
// fail, even while the box still lists it as active
TEST_F(PluginsTest, FritzboxOwnHold)
{
	if (!jsengine_available())
		GTEST_SKIP() << "no jsengine";
	FakeBox box;
	ASSERT_TRUE(box.start());
	std::string script = (std::filesystem::current_path() / "plugin/fritzbox.js").string();
	// hold of all 1 min; the laptop (198.51.100.20, no answer here) and
	// 127.0.0.1 (answers) 0.1 min = 6 s, longer than a probe round
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ {
		{ "path", script },
		{ "options", { { "url", "http://127.0.0.1:" + std::to_string(FakeBox::PORT) },
			{ "user", "in10d" }, { "password", "secret" },
			// the box asked every 3 s, more often than the hold
			{ "interval", 0.05 }, { "hold", 1 },
			{ "probe_interval", 1 }, { "probe_ports", { 1 } },
			{ "holds", { { "LAPTOP", 0.1 }, { "127.0.0.1", 0.1 } } },
			{ "devices", { "laptop", "127.0.0.1" } } } } } }) } } } });
	plugins.action(ACT_INITIALIZED);
	std::string rx = wait_file("fritzbox/rx_bytes");
	if (rx.empty()) {
		std::string st = read_file("status/fritzbox");
		plugins.cleanup();
		if (st.find("http not available") != std::string::npos)
			GTEST_SKIP() << "jsengine built without libcurl";
		FAIL() << st;
	}
	// both there once the first probes are in (the laptop by the box)
	auto wait_for = [](const std::string& f, const std::string& want) {
		std::string v;
		for (int i = 0; i < 160 && v != want; i++) {
			v = wait_file(f);
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		return v;
	};
	EXPECT_EQ(wait_for("fritzbox/devices/127.0.0.1/active", "1\n"), "1\n");
	EXPECT_EQ(read_file("fritzbox/devices/laptop/via"), "box\n");
	// listed on the box all the time, but its probes fail: away
	std::string away;
	for (int i = 0; i < 400 && away != "0\n"; i++) {
		away = wait_file("fritzbox/devices/laptop/active");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_EQ(away, "0\n");
	EXPECT_TRUE(box.laptop_on);
	// and stays away, though the box lists it at every poll; the one
	// that answers stays
	bool stayed = true, kept = true;
	for (int i = 0; i < 100; i++) {
		stayed = stayed && wait_file("fritzbox/devices/laptop/active") == "0\n";
		kept = kept && read_file("fritzbox/devices/127.0.0.1/active") == "1\n";
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_TRUE(stayed);
	EXPECT_TRUE(kept);
	plugins.cleanup();
}

// polls the plugins until f() holds, at most ms
static bool wait_until(const std::function<bool()>& f, int ms)
{
	for (int i = 0; i < ms / 50; i++) {
		plugins.action(ACT_PERIODIC_SECOND);
		if (f())
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	return f();
}

// the WLAN by itself: off with nobody at home, on again with a motion,
// off in a quiet night, and the hold time standing still meanwhile
TEST_F(PluginsTest, FritzboxWlanAuto)
{
	if (!jsengine_available())
		GTEST_SKIP() << "no jsengine";
	// a motion detector on PIO 5
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	auto* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	std::string role = "pin.5/role";
	ASSERT_EQ(dev->fs_write(role, "motion", 6), 6);

	FakeBox box;
	ASSERT_TRUE(box.start());
	std::string script = (std::filesystem::current_path() / "plugin/fritzbox.js").string();
	// 0.05 min = 3 s for hold, away and quiet; no night yet
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ {
		{ "path", script },
		{ "options", { { "url", "http://127.0.0.1:" + std::to_string(FakeBox::PORT) },
			{ "user", "in10d" }, { "password", "secret" },
			{ "interval", 0.05 }, { "hold", 0.05 }, { "probe_interval", 0 },
			{ "wlan_off_away", 0.05 }, { "wlan_quiet", 0.05 }, { "wlan_off_night", 0 },
			// the whole day, bar a minute
			{ "night", "00:00-23:59" },
			{ "users", { { "anna", { "laptop" } } } } } } } }) } } } });
	plugins.action(ACT_INITIALIZED);
	if (wait_file("fritzbox/rx_bytes").empty()) {
		std::string st = read_file("status/fritzbox");
		plugins.cleanup();
		dev->fs_write(role, "", 0);
		if (st.find("http not available") != std::string::npos)
			GTEST_SKIP() << "jsengine built without libcurl";
		FAIL() << st;
	}
	ASSERT_TRUE(wait_until([] { return read_file("fritzbox/home") == "1\n"; }, 5000));
	EXPECT_TRUE(box.wlan[1]);

	// the WLAN went off on the box between two polls (its own timer),
	// then the owSlave switches a light by itself (no event for it, only
	// its state): the box is asked, the WLAN on again
	std::string role2 = "pin.2/role";
	uint8_t cfg2 = dev->cfg[CFG_PIN_ID + 2];
	dev->cfg[CFG_PIN_ID + 2] = CFG_OUT_LOW;
	ASSERT_EQ(dev->fs_write(role2, "light", 5), 5);
	wait_until([] { return false; }, 300);
	box.wlan[1] = false;
	box.wlan[2] = false;
	{
		auto lk = dev->lock();
		dev->data[PIO_OUT] ^= 1 << 2;
	}
	EXPECT_TRUE(wait_until([&] { return box.wlan[1] && box.wlan[2]; }, 5000))
		<< read_file("status/fritzbox");
	EXPECT_NE(read_file("status/fritzbox").find("activity light "), std::string::npos);

	// only the 5 GHz band off: an activity switches it on too, and the
	// box misses the first request for it, so it is asked again
	box.wlan[2] = false;
	ASSERT_TRUE(wait_until([] { return read_file("status/fritzbox").find("wlan 2 off") != std::string::npos; }, 10000))
		<< read_file("status/fritzbox");
	box.ignore_set = 2;
	{
		auto lk = dev->lock();
		dev->data[PIO_OUT] ^= 1 << 2;
	}
	EXPECT_TRUE(wait_until([&] { return box.wlan[1] && box.wlan[2]; }, 5000))
		<< read_file("status/fritzbox");
	EXPECT_EQ(box.ignore_set, 0);

	// anna leaves: away after the hold time, the WLAN off 3 s later
	box.laptop_on = false;
	EXPECT_TRUE(wait_until([] { return read_file("fritzbox/home") == "0\n"; }, 10000));
	EXPECT_TRUE(wait_until([&] { return !box.wlan[1] && !box.wlan[2]; }, 10000))
		<< read_file("status/fritzbox");
	EXPECT_TRUE(box.wlan[3]);   // the guests' stays
	EXPECT_TRUE(wait_until([] { return read_file("fritzbox/wlan") == "0\n"; }, 3000));

	// something moves: the WLAN on, someone is at home
	json alarm = { { "bus", 1 }, { "rom", "29.0701F8FE6677F4" }, { "latch", 1 << 5 }, { "sensed", 1 << 5 } };
	plugins.action(ACT_ALARM_AFTER, 1, &alarm);
	EXPECT_TRUE(wait_until([&] { return box.wlan[1] && box.wlan[2]; }, 5000));
	EXPECT_TRUE(wait_until([] { return read_file("fritzbox/home") == "1\n"; }, 3000));
	EXPECT_NE(read_file("status/fritzbox").find("activity motion "), std::string::npos)
		<< read_file("status/fritzbox");
	// another pin of it, or another device: nothing
	json other = { { "bus", 1 }, { "rom", "29.0701F8FE6677F4" }, { "latch", 1 << 4 } };
	plugins.action(ACT_ALARM_AFTER, 1, &other);

	// a quiet night: anna is home, the traffic (about 2700 kbit/s) below
	// the limit, nothing moved for 3 s
	box.laptop_on = true;
	ASSERT_TRUE(wait_until([] { return read_file("fritzbox/users/anna/present") == "1\n"; }, 5000));
	EXPECT_EQ(plugins.option_set("jsengine", { "fritzbox", "options", "wlan_off_night" }, "100000"), 0);
	EXPECT_TRUE(wait_until([&] { return !box.wlan[1]; }, 10000)) << read_file("status/fritzbox");
	// the phone left with the WLAN: anna stays at home past the hold time
	box.laptop_on = false;
	wait_until([] { return false; }, 4000);
	EXPECT_EQ(read_file("fritzbox/users/anna/present"), "1\n") << read_file("status/fritzbox");
	EXPECT_EQ(read_file("fritzbox/home"), "1\n");

	// a light on: the WLAN back; the time off not counted, anna goes
	// only a hold time later
	EXPECT_EQ(plugins.option_set("jsengine", { "fritzbox", "options", "wlan_off_night" }, "0"), 0);
	json light = { { "bus", 1 }, { "rom", "29.0701F8FE6677F4" }, { "pio", 1 },
		{ "changed", json::array({ { { "pin", 1 }, { "on", true }, { "role", "light" } } }) } };
	plugins.action(ACT_DEV_CHANGE, 1, &light);
	EXPECT_TRUE(wait_until([&] { return box.wlan[1] && box.wlan[2]; }, 5000));
	EXPECT_EQ(read_file("fritzbox/users/anna/present"), "1\n");
	EXPECT_TRUE(wait_until([] { return read_file("fritzbox/users/anna/present") == "0\n"; }, 10000));

	plugins.cleanup();
	dev->fs_write(role, "", 0);
	dev->fs_write(role2, "", 0);
	dev->cfg[CFG_PIN_ID + 2] = cfg2;
}

// cards of other plugins on the page: web/ files, and their switches
TEST_F(PluginsTest, WebPanels)
{
	if (!jsengine_available() || !web_available())
		GTEST_SKIP() << "no jsengine or web plugin";
	write_js(R"JS(
		var sw = false, wrote = "";
		function onRead(path) {
			if (path == "web/test")
				return JSON.stringify([
					{ title: "Second", order: 2, rows: [ { label: "x", value: 5 } ] },
					{ title: "First", order: 1, rows: [
						{ label: "Pump", on: sw, switch: "js/sw" },
						{ label: "Mode", value: "eco", on: true } ] },
					{ rows: [ { label: "no title" } ] } ]);
			if (path == "web/broken")
				return "{ nope";
			if (path == "js/wrote")
				return wrote;
			return "";
		}
		function onWrite(path, data) {
			if (path != "js/sw")
				return false;
			sw = data.trim() == "1";
			wrote += data + ";";
			return true;
		}
		function onAction(code) {
			if (code == 2) {
				ow.file_add("web/test", 4096);
				ow.file_add("web/broken", 64);
				ow.file_add("js/sw", 8);
				ow.file_add("js/other", 8);
				ow.file_add("js/wrote", 64);
			}
			return 0;
		}
	)JS");
	plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" } } } });
	plugins.load(json{ { "jsengine", { { "script", js_path() } } } });
	plugins.action(ACT_INITIALIZED);
	plugins.action(ACT_READY);

	auto [st, body] = http("GET", "/api/state");
	ASSERT_EQ(st, 200);
	json p = json::parse(body)["panels"];
	ASSERT_EQ(p.size(), 2u) << body;
	EXPECT_EQ(p[0]["title"], "First");
	EXPECT_EQ(p[1]["title"], "Second");
	EXPECT_EQ(p[1]["rows"][0]["value"], "5");
	EXPECT_EQ(p[0]["rows"][0]["switch"], "js/sw");
	EXPECT_EQ(p[0]["rows"][0]["on"], false);
	EXPECT_EQ(p[0]["rows"][1]["value"], "eco");

	// a switch of a card: written on the next second
	EXPECT_EQ(http("POST", "/api/file", R"({"path": "js/sw", "value": true})").first, 200);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("js/wrote"), "1;");
	std::tie(st, body) = http("GET", "/api/state");
	EXPECT_EQ(json::parse(body)["panels"][0]["rows"][0]["on"], true) << body;

	// a file no card has, a bad request
	EXPECT_EQ(http("POST", "/api/file", R"({"path": "js/other", "value": true})").first, 403);
	EXPECT_EQ(http("POST", "/api/file", R"({"path": "js/sw"})").first, 400);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("js/wrote"), "1;");
	plugins.cleanup();
}

// the settings page: every setting with its default, secrets masked,
// a write checked by the schema and done on the next second
TEST_F(PluginsTest, WebSettings)
{
	if (!jsengine_available() || !web_available())
		GTEST_SKIP() << "no jsengine or web plugin";
	write_js(R"JS(
		var OPTIONS = {
			level: { default: 3, type: "number", min: 0, max: 9, doc: "a level" },
			mode: { default: "a", enum: [ "a", "b" ] },
			token: { default: "", type: "string", secret: true },
			fixed: { default: 1, type: "number", web: false },
		};
		function onAction(code) { return 0; }
	)JS");
	auto load = [&](const std::string& mode) {
		plugins.cleanup();
		plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" }, { "settings", mode } } } });
		plugins.load(json{ { "jsengine", { { "scripts", json::array({ { { "path", js_path() },
			{ "options", { { "token", "abc" }, { "other", "free" }, { "list", { 1, 2 } } } } } }) } } } });
		plugins.action(ACT_INITIALIZED);
		plugins.action(ACT_READY);
	};
	load("rw");
	std::string name = std::filesystem::path(js_path()).stem().string();

	auto [st, body] = http("GET", "/api/settings");
	ASSERT_EQ(st, 200);
	json j = json::parse(body);
	EXPECT_EQ(j["mode"], "rw");
	json js, web;
	for (const auto& p : j["plugins"]) {
		if (p["name"] == "jsengine")
			js = p;
		if (p["name"] == "web")
			web = p;
	}
	EXPECT_EQ(j["plugins"][0]["name"], "in10dfs");
	ASSERT_TRUE(js.is_object()) << body;
	EXPECT_EQ(js["schema"][name]["options"]["level"]["default"], 3);
	EXPECT_EQ(js["options"][name]["options"]["token"], "********");
	EXPECT_EQ(web["schema"]["port"]["web"], false);

	auto post = [&](const std::vector<std::string>& path, const std::string& v, const char* plugin = "jsengine") {
		return http("POST", "/api/settings", json{ { "plugin", plugin }, { "path", path }, { "value", v } }.dump());
	};
	// checked by the schema, written on the next second
	EXPECT_EQ(post({ name, "options", "level" }, "7").first, 200);
	EXPECT_EQ(post({ name, "options", "mode" }, "b").first, 200);
	EXPECT_EQ(post({ name, "options", "other" }, "changed").first, 200);
	plugins.action(ACT_PERIODIC_SECOND);
	json o = plugins.options_of("jsengine")[name]["options"];
	EXPECT_EQ(o["level"], 7);
	EXPECT_EQ(o["mode"], "b");
	EXPECT_EQ(o["other"], "changed");
	auto bad = post({ name, "options", "level" }, "12");
	EXPECT_EQ(bad.first, 400);
	EXPECT_NE(bad.second.find("above 9"), std::string::npos) << bad.second;
	EXPECT_EQ(post({ name, "options", "level" }, "x").first, 400);
	EXPECT_EQ(post({ name, "options", "mode" }, "c").first, 400);
	// not from the page: web false, a script's path, a list, unknown
	EXPECT_EQ(post({ name, "options", "fixed" }, "2").first, 403);
	EXPECT_EQ(post({ name, "path" }, "/etc/x.js").first, 403);
	EXPECT_EQ(post({ name, "options", "list" }, "[3]").first, 403);
	EXPECT_EQ(post({ name, "options", "nothing" }, "1").first, 403);
	EXPECT_EQ(post({ "port" }, "81", "web").first, 403);
	EXPECT_EQ(post({ "x" }, "1", "nosuch").first, 404);
	// the daemon's
	EXPECT_EQ(post({ "save_interval" }, "120", "in10dfs").first, 200);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(plugins.settings_all()[0]["options"]["save_interval"], 120);
	EXPECT_EQ(post({ "save_interval" }, "0", "in10dfs").first, 200);
	plugins.action(ACT_PERIODIC_SECOND);

	// read only, and none
	load("ro");
	EXPECT_EQ(http("GET", "/api/settings").first, 200);
	EXPECT_EQ(post({ name, "options", "level" }, "1").first, 403);
	load("off");
	EXPECT_EQ(http("GET", "/api/settings").first, 404);
	plugins.cleanup();
}

// heating/state on the page, and the text its controls may write
TEST_F(PluginsTest, WebHeating)
{
	if (!jsengine_available() || !web_available())
		GTEST_SKIP() << "no jsengine or web plugin";
	write_js(R"JS(
		var wrote = "";
		function onRead(path) {
			if (path == "heating/state")
				return JSON.stringify({ mode: "shadow", rooms: [ { name: "buero", temp: 20.5 } ],
					controls: [ "heating/buero/boost", "heating/../js/wrote", "js/wrote", 5 ] });
			if (path == "js/wrote")
				return wrote;
			return "";
		}
		function onWrite(path, data) {
			wrote += path + "=" + data + ";";
			return true;
		}
		function onAction(code) {
			if (code == 2) {
				ow.file_add("heating/state", 4096);
				ow.file_add("heating/buero/boost", 16);
				ow.file_add("js/wrote", 256);
			}
			return 0;
		}
	)JS");
	plugins.load(json{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" } } } });
	plugins.load(json{ { "jsengine", { { "script", js_path() } } } });
	plugins.action(ACT_INITIALIZED);
	plugins.action(ACT_READY);

	auto [st, body] = http("GET", "/api/state");
	ASSERT_EQ(st, 200);
	json h = json::parse(body)["heating"];
	ASSERT_TRUE(h.is_object()) << body;
	EXPECT_EQ(h["mode"], "shadow");
	EXPECT_EQ(h["rooms"][0]["name"], "buero");
	EXPECT_FALSE(h.contains("controls"));

	// text to a control, written on the next second
	EXPECT_EQ(http("POST", "/api/file", R"({"path": "heating/buero/boost", "value": "60 2"})").first, 200);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("js/wrote"), "heating/buero/boost=60 2;");

	// not a control (outside heating/), on/off to a control, bad text
	EXPECT_EQ(http("POST", "/api/file", R"({"path": "js/wrote", "value": "x"})").first, 403);
	EXPECT_EQ(http("POST", "/api/file", R"({"path": "heating/../js/wrote", "value": "x"})").first, 403);
	EXPECT_EQ(http("POST", "/api/file", R"({"path": "heating/buero/boost", "value": true})").first, 403);
	EXPECT_EQ(http("POST", "/api/file", R"({"path": "heating/buero/boost", "value": ""})").first, 400);
	EXPECT_EQ(http("POST", "/api/file", R"({"path": "heating/buero/boost", "value": "1\n2"})").first, 400);
	EXPECT_EQ(http("POST", "/api/file",
		R"({"path": "heating/buero/boost", "value": "123456789012345678901234567890123"})").first, 400);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("js/wrote"), "heating/buero/boost=60 2;");
	plugins.cleanup();
}

// ow.file_read(): a file of another script, nested in a callback, not one
// of its own; ow.config_set(): a setting kept in the config
TEST_F(PluginsTest, JsEngineFileReadConfigSet)
{
	if (!jsengine_available())
		GTEST_SKIP() << "no jsengine";
	std::string dir = (std::filesystem::current_path() / "js_fr").string();
	std::filesystem::create_directories(dir);
	std::string a = dir + "/a.js", b = dir + "/b.js";
	write_js(R"JS(
		var v = "x";
		ow.file_add("js/a", 8);
		function onRead(path) { return v; }
		function onWrite(path, data) { v = data; return true; }
	)JS", a);
	write_js(R"JS(
		var got = "", own = "", w = "";
		ow.file_add("js/b", 64);
		function onRead(path) { return got + ";" + own + ";" + w; }
		function onAction(code) {
			if (code != 4)
				return 0;
			got = ow.file_read("js/a");
			own = String(ow.file_read("js/b"));
			// another script's file runs its onWrite(), the own one
			// and one nobody has are refused
			if (got == "y")
				w = ow.file_write("js/a", "z") + "/" + ow.file_write("js/b", "q")
					+ "/" + ow.file_write("nope/x", 1);
			ow.config_set("seen", { v: got, n: 2 });
			ow.config_set("gone");
			return 0;
		}
	)JS", b);
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ a,
		{ { "path", b }, { "options", { { "gone", 1 } } } } }) } } } });
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("js/b"), "x;null;");
	EXPECT_EQ(plugins.file_write("js/a", "y", 1), 1);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("js/b"), "y;null;true/false/false");
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("js/b"), "z;null;true/false/false");
	json o = plugins.options_of("jsengine")["b"]["options"];
	EXPECT_EQ(o, json({ { "seen", { { "v", "z" }, { "n", 2 } } } })) << o.dump();
	plugins.cleanup();
	std::filesystem::remove_all(dir);
}

// a script switches a pin: the change the device reports back at once
// reaches all scripts right after the handler, instead of being lost
TEST_F(PluginsTest, JsEngineDeferredChange)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";

	ow.init();
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	dev->cfg[CFG_PIN_ID + 2] = CFG_OUT_LOW;
	dev->cfg[CFG_PIN_ID + 3] = CFG_OUT_LOW;
	dev->data[PIO_OUT] = 0xff;
	std::string dir = (std::filesystem::current_path() / "js_def").string();
	std::filesystem::create_directories(dir);
	std::string a = dir + "/a.js", b = dir + "/b.js";
	// a switches pin 2 on a second tick; with "loop" it switches pin 3
	// on every change, which would never end
	write_js(R"JS(
		var loop = false, n = 0;
		ow.file_add("js/a", 8);
		function onWrite(p, d) { loop = d == "loop"; return true; }
		function onRead(p) { return String(n); }
		function onAction(code, val, data) {
			if (code == 4 && !loop && n++ == 0)
				ow.pin_switch("29.0701F8FE6677F4", 2, ow.ON);
			if (code == 8 && loop)
				ow.pin_switch("29.0701F8FE6677F4", 3, (n++ % 2) ? ow.ON : ow.OFF);
			return 0;
		}
	)JS", a);
	// b only counts the changes it gets
	write_js(R"JS(
		var changes = 0;
		ow.file_add("js/b", 8);
		function onRead(p) { return String(changes); }
		function onAction(code, val, data) {
			if (code == 8 && data && data.rom == "29.0701F8FE6677F4")
				changes++;
			return 0;
		}
	)JS", b);
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ a, b }) } } } });
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(dev->data[PIO_OUT] & (1 << 2), 0);
	EXPECT_EQ(read_file("js/b"), "1");

	// switching on every change: stopped after a bound, not forever
	EXPECT_EQ(plugins.file_write("js/a", "loop", 4), 4);
	ActionEvent ev{ ACT_DEV_CHANGE, 0, nullptr };
	json d = { { "rom", "29.0701F8FE6677F4" } };
	ev.data = &d;
	plugins.action(ev.code, ev.val, ev.data);
	int changes = std::stoi(read_file("js/b"));
	EXPECT_GT(changes, 10);
	EXPECT_LT(changes, 100);
	logger.set_level(lvl);
	plugins.cleanup();
	std::filesystem::remove_all(dir);
}

// minutes to add to now for the local time y-m-d h:00
static long shift_to(int y, int m, int d, int h)
{
	std::tm tm{};
	tm.tm_year = y - 1900;
	tm.tm_mon = m - 1;
	tm.tm_mday = d;
	tm.tm_hour = h;
	tm.tm_isdst = -1;
	return (long)((std::mktime(&tm) - std::time(nullptr)) / 60);
}

/* heating.js: the profile by day type (a holiday is a weekend day),
   the relays with hysteresis and factor, window, boost, vacation,
   away, preheat, shadow mode */
TEST_F(PluginsTest, HeatingScript)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";
	ow.init();
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_device(1, "28.0501FAFE6677A0");
	ow.update_data();
	ow.begin();
	auto* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	auto* sen = (ds1820*)ow.find(0x280501FAFE6677A0);
	ASSERT_NE(dev, nullptr);
	ASSERT_NE(sen, nullptr);
	dev->cfg[CFG_PIN_ID + 2] = CFG_OUT_LOW;
	dev->cfg[CFG_PIN_ID + 3] = CFG_OUT_LOW;
	dev->data[PIO_OUT] = 0xff;
	sen->temp = 19.0f;
	sen->temp_ok = true;
	sen->hum = 0xff;
	auto on = [&](int pin) { return (dev->data[PIO_OUT] & (1 << pin)) == 0; };

	// fritzbox/home of a stand-in script
	std::string dir = (std::filesystem::current_path() / "js_heat").string();
	std::filesystem::create_directories(dir);
	std::string fb = dir + "/fb.js";
	// and weather/hourly: 48 hours of the option "outside" °C from the
	// hour the shifted clock is in
	write_js(R"JS(
		var home = "1";
		ow.file_add("fritzbox/home", 4);
		ow.file_add("weather/hourly", 8192);
		function onRead(p) {
			if (p == "weather/hourly") {
				var t = ow.config("outside");
				if (t === null || t === undefined)
					return "";
				var h0 = Math.floor((Date.now() + ow.config("shift") * 60000) / 3600000) * 3600;
				var a = [];
				var sun = ow.config("sun") || 0;
				for (var i = 0; i < 48; i++)
					a.push([ h0 + i * 3600, t, sun ]);
				return JSON.stringify({ fetched: h0, hours: a });
			}
			return home + "\n";
		}
		function onWrite(p, d) { home = d.trim(); return true; }
	)JS", fb);
	std::string script = (std::filesystem::current_path() / "plugin/heating.js").string();
	json room = { { "sensor", "28.0501FAFE6677A0" },
		{ "relays", { { { "rom", "29.0701F8FE6677F4" }, { "pin", 2 } },
			{ { "rom", "29.0701F8FE6677F4" }, { "pin", 3 }, { "factor", 0.5 } } } },
		{ "workday", { { "00:00", 18 }, { "10:20", 22 } } },
		{ "weekend", { { "00:00", 21 } } },
		{ "min_switch", 0 } };
	auto load = [&](const std::string& mode, long shift, json extra = json::object(),
			json outside = nullptr, double sun = 0) {
		plugins.cleanup();
		json o = { { "mode", mode }, { "holiday_state", "BW" }, { "time_shift_min", shift },
			{ "presence_day", "00:00-23:59" }, { "away_after", 0 },
			{ "rooms", { { "living", room } } } };
		o.update(extra);
		plugins.load(json{ { "jsengine", { { "scripts", json::array({
			{ { "path", fb }, { "options", { { "shift", shift }, { "outside", outside }, { "sun", sun } } } },
			{ { "path", script }, { "options", o } } }) } } } });
		plugins.action(ACT_PERIODIC_SECOND);
	};
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// Friday 2026-12-25, a holiday: the weekend profile, 21 °C
	long xmas = shift_to(2026, 12, 25, 10);
	load("on", xmas);
	EXPECT_EQ(read_file("heating/living/target"), "21.00\n");
	EXPECT_TRUE(on(2));
	// the relay with a factor starts with its part of the cycle
	EXPECT_TRUE(on(3));
	std::string stt = read_file("status/heating");
	EXPECT_NE(stt.find("mode on, weekend"), std::string::npos) << stt;
	EXPECT_NE(stt.find("living: 19.00 -> 21.00 °C, on (profile)"), std::string::npos) << stt;
	// warm enough: off above target + hysteresis, not before
	sen->temp = 21.1f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));
	sen->temp = 21.25f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	EXPECT_FALSE(on(3));

	// a window open: off however cold
	sen->temp = 18.0f;
	sen->win_open = true;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	EXPECT_NE(read_file("status/heating").find("off (window)"), std::string::npos) << read_file("status/heating");
	sen->win_open = false;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));

	// a door contact of the room (level 1 open): open once it was for
	// its delay, then off; closed again, on
	dev->pins[5].role = PinRole::contact;
	dev->data[PIO_LS] = 0x00;
	json door = room;
	door["windows"] = { { { "rom", "29.0701F8FE6677F4" }, { "pin", 5 }, { "delay", 0.2 } },
		"28.FFFFFFFFFFFFFF" };
	load("on", xmas, json{ { "rooms", { { "living", door } } } });
	EXPECT_TRUE(on(2));
	dev->data[PIO_LS] = 1 << 5;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));
	std::this_thread::sleep_for(std::chrono::milliseconds(250));
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	EXPECT_NE(read_file("status/heating").find("off (window), open: "), std::string::npos)
		<< read_file("status/heating");
	json hw = json::parse(read_file("heating/state"), nullptr, false);
	EXPECT_EQ(hw["rooms"][0]["windows"].size(), 1u) << hw.dump();
	// the sensor's name, which the sparkline of the room is found by
	EXPECT_EQ(hw["rooms"][0]["sensor"], sen->display_name()) << hw.dump();
	dev->data[PIO_LS] = 0x00;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));

	// closed again after an opening: twice as long without heating while
	// the room warms up by itself (here about 1 s open, 2 s after); not
	// when more than 1 K below the target
	float cold = sen->temp;
	sen->temp = 20.5f;
	dev->data[PIO_LS] = 1 << 5;
	plugins.action(ACT_PERIODIC_SECOND);
	std::this_thread::sleep_for(std::chrono::milliseconds(250));
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	std::this_thread::sleep_for(std::chrono::milliseconds(800));
	dev->data[PIO_LS] = 0x00;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	EXPECT_NE(read_file("status/heating").find("(recover)"), std::string::npos) << read_file("status/heating");
	std::this_thread::sleep_for(std::chrono::milliseconds(2000));
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));
	sen->temp = cold;
	dev->pins[5].role = PinRole::none;
	load("on", xmas);

	// boost: 2 K more for a while; 0 ends it
	EXPECT_EQ(plugins.file_write("heating/living/boost", "30 2", 4), 4);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("heating/living/target"), "23.00\n");
	EXPECT_EQ(read_file("heating/living/boost"), "30\n");
	EXPECT_EQ(plugins.file_write("heating/living/boost", "0", 1), 1);
	EXPECT_LT(plugins.file_write("heating/living/boost", "x", 1), 0);
	// the room far above the target (an evening): the boost heats 1 K
	// above the room as it was when the boost began
	float was = sen->temp;
	sen->temp = 22.5f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	EXPECT_EQ(plugins.file_write("heating/living/boost", "30 1", 4), 4);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("heating/living/target"), "23.50\n");
	EXPECT_TRUE(on(2));
	// it stays where it began, not moving with the room
	sen->temp = 23.0f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("heating/living/target"), "23.50\n");
	EXPECT_EQ(plugins.file_write("heating/living/boost", "0", 1), 1);
	sen->temp = was;
	plugins.action(ACT_PERIODIC_SECOND);

	// vacation: 4 K less, kept in the options
	EXPECT_EQ(plugins.file_write("heating/vacation", "1", 1), 1);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("heating/living/target"), "17.00\n");
	EXPECT_EQ(plugins.options_of("jsengine")["heating"]["options"]["vacation"], true);
	EXPECT_EQ(plugins.file_write("heating/vacation", "0", 1), 1);

	// a room not in use: 3 K less, kept in the options; vacation's 4 K wins
	EXPECT_EQ(read_file("heating/living/absent"), "0\n");
	EXPECT_EQ(plugins.file_write("heating/living/absent", "1", 1), 1);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("heating/living/target"), "18.00\n");
	EXPECT_EQ(read_file("heating/living/absent"), "1\n");
	EXPECT_NE(read_file("status/heating").find("(absent)"), std::string::npos);
	EXPECT_EQ(plugins.options_of("jsengine")["heating"]["options"]["absent"]["living"], 0);
	EXPECT_EQ(plugins.file_write("heating/vacation", "1", 1), 1);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("heating/living/target"), "17.00\n");
	EXPECT_EQ(plugins.file_write("heating/vacation", "0", 1), 1);
	EXPECT_LT(plugins.file_write("heating/living/absent", "x", 1), 0);
	EXPECT_EQ(plugins.file_write("heating/living/absent", "0", 1), 1);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("heating/living/target"), "21.00\n");
	// for some minutes: ends by itself
	EXPECT_EQ(plugins.file_write("heating/living/absent", "90", 1), 1);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("heating/living/target"), "18.00\n");
	EXPECT_EQ(json::parse(read_file("heating/state"))["rooms"][0]["absent"], true);
	// until a time
	EXPECT_EQ(plugins.file_write("heating/living/absent", "23:59", 5), 5);
	EXPECT_EQ(json::parse(read_file("heating/state"))["rooms"][0]["absent_until"], "23:59");
	EXPECT_EQ(plugins.file_write("heating/living/absent", "0", 1), 1);
	plugins.action(ACT_PERIODIC_SECOND);

	// nobody at home: 2 K less
	EXPECT_EQ(plugins.file_write("fritzbox/home", "0", 1), 1);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("heating/living/target"), "19.00\n");
	EXPECT_EQ(plugins.file_write("fritzbox/home", "1", 1), 1);

	// no reading: off
	sen->temp_ok = false;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	sen->temp_ok = true;

	// Monday 2026-12-28 10:00, a workday: 18 °C, at 10:00 the 22 °C of
	// 10:20 already (preheat 30 min)
	sen->temp = 19.0f;
	load("on", shift_to(2026, 12, 28, 10));
	EXPECT_EQ(read_file("heating/living/target"), "22.00\n");
	EXPECT_NE(read_file("status/heating").find("on (preheat)"), std::string::npos) << read_file("status/heating");
	load("on", shift_to(2026, 12, 28, 10), json{ { "preheat", 10 } });
	EXPECT_EQ(read_file("heating/living/target"), "18.00\n");
	EXPECT_FALSE(on(2));
	// before the first time of the day: the last of the day before, a
	// Sunday (weekend)
	json early = room;
	early["workday"] = { { "06:00", 20 } };
	early["weekend"] = { { "08:00", 21 }, { "22:00", 17.5 } };
	load("on", shift_to(2026, 12, 28, 5), json{ { "rooms", { { "living", early } } } });
	EXPECT_EQ(read_file("heating/living/target"), "17.50\n");

	// the forecast: a mild day is summer, no heating but the frost guard
	sen->temp = 19.0f;
	load("on", xmas, json::object(), 18.0);
	EXPECT_EQ(read_file("heating/living/target"), "12.00\n");
	EXPECT_FALSE(on(2));
	EXPECT_NE(read_file("status/heating").find("outside 18.0 °C, next 24 h 18.0 to 18.0 °C, summer"),
		std::string::npos) << read_file("status/heating");
	load("on", xmas, json{ { "season", false } }, 18.0);
	EXPECT_EQ(read_file("heating/living/target"), "21.00\n");
	load("on", xmas, json::object(), 2.0);
	EXPECT_EQ(read_file("heating/living/target"), "21.00\n");
	json ho = json::parse(read_file("heating/state"), nullptr, false)["outside"];
	EXPECT_EQ(ho["now"], 2.0) << ho.dump();
	EXPECT_EQ(ho["summer"], false);

	// the sun to come: 120 of 300 W/m², 0.2 of 0.5 K less; all of it
	// from 300 on; none without the option, and not for a boost
	json solar = { { "solar", { { "less", 0.5 }, { "full", 300 }, { "hours", 4 } } } };
	load("on", xmas, solar, 2.0, 120);
	EXPECT_EQ(read_file("heating/living/target"), "20.80\n");
	EXPECT_NE(read_file("status/heating").find("(solar)"), std::string::npos) << read_file("status/heating");
	EXPECT_EQ(json::parse(read_file("heating/state"))["rooms"][0]["solar"], 0.2);
	load("on", xmas, solar, 2.0, 600);
	EXPECT_EQ(read_file("heating/living/target"), "20.50\n");
	EXPECT_EQ(plugins.file_write("heating/living/boost", "30 1", 4), 4);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_EQ(read_file("heating/living/target"), "22.00\n");
	load("on", xmas, json::object(), 2.0, 600);
	EXPECT_EQ(read_file("heating/living/target"), "21.00\n");

	// kept over a reload (a deploy) or a restart in _state: today's
	// minutes on and a boost; the minutes of another day not
	json kept = { { "on_ms", 1800000 }, { "boost_until", 4102444800000.0 }, { "boost_k", 1 },
		{ "hist", json::array({ json::array({ 1, 20.5 }) }) } };
	load("on", xmas, json{ { "_state", { { "day", "2026-12-25" }, { "rooms", { { "living", kept } } } } } }, 2.0);
	EXPECT_EQ(read_file("heating/living/target"), "22.00\n");
	EXPECT_EQ(json::parse(read_file("heating/state"))["rooms"][0]["on_today"], 30);
	json saved = plugins.options_of("jsengine")["heating"]["options"]["_state"];
	EXPECT_EQ(saved["day"], "2026-12-25") << saved.dump();
	EXPECT_GE(saved["rooms"]["living"]["on_ms"].get<double>(), 1800000.0) << saved.dump();
	EXPECT_EQ(saved["rooms"]["living"]["boost_k"], 1) << saved.dump();
	load("on", xmas, json{ { "_state", { { "day", "2026-12-24" }, { "rooms", { { "living", kept } } } } } }, 2.0);
	EXPECT_EQ(read_file("heating/living/target"), "22.00\n");
	EXPECT_EQ(json::parse(read_file("heating/state"))["rooms"][0]["on_today"], 0);

	// preheat by the forecast: 60 + 5 * (10 - 0) = 110 min before 10:20
	long monday = shift_to(2026, 12, 28, 10);
	json po = { { "base", 60 }, { "per_k", 5 }, { "ref", 10 }, { "min", 60 }, { "max", 180 } };
	load("on", monday, json{ { "preheat", 10 }, { "preheat_outside", po } }, 0.0);
	EXPECT_EQ(read_file("heating/living/target"), "22.00\n");
	EXPECT_EQ(json::parse(read_file("heating/state"))["rooms"][0]["preheat"], 110);
	// no forecast: the fixed preheat
	load("on", monday, json{ { "preheat", 10 }, { "preheat_outside", po } });
	EXPECT_EQ(read_file("heating/living/target"), "18.00\n");

	// early_off: off at 21 - 0.5 + 0.2, on again below 21 - 0.5 - 0.2;
	// a heating phase as events, then the overshoot after it
	LogLevel quiet = logger.get_level();
	logger.set_level(LogLevel::EVENT);
	testing::internal::CaptureStdout();
	sen->temp = 19.0f;
	load("on", xmas, json{ { "early_off", 0.5 } }, 2.0);
	EXPECT_TRUE(on(2));
	sen->temp = 20.65f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));
	sen->temp = 20.75f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	sen->temp = 21.0f;
	plugins.action(ACT_PERIODIC_SECOND);
	sen->temp = 20.78f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	sen->temp = 20.25f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));
	std::string ev = testing::internal::GetCapturedStdout();
	logger.set_level(quiet);
	EXPECT_NE(ev.find("heating room=living phase=on temp=19.00 target=21.00 outside=2.0"), std::string::npos) << ev;
	EXPECT_NE(ev.find("heating room=living phase=off minutes=0 temp=20.75 rise=1.75 reached=- outside=2.0"),
		std::string::npos) << ev;
	EXPECT_NE(ev.find("heating room=living overshoot=0.25 peak=21.00 after=0 outside=2.0"), std::string::npos) << ev;

	// pwm: a part of each cycle by the expected temperature; no trend
	// yet, so the temperature now: 0.5 K below, half of the cycle
	json pw = { { "control", "pwm" }, { "pwm_cycle", 20 }, { "pwm_min", 4 } };
	sen->temp = 20.5f;
	load("on", xmas, pw, 2.0);
	EXPECT_TRUE(on(2));
	json hp = json::parse(read_file("heating/state"))["rooms"][0];
	EXPECT_EQ(hp["control"], "pwm");
	EXPECT_EQ(hp["duty"], 0.5);
	EXPECT_EQ(hp["cycle_on"], 10);
	EXPECT_NE(read_file("status/heating").find("pwm 10 min of the cycle"), std::string::npos)
		<< read_file("status/heating");
	// 0.05 K below: 1 min, less than half of pwm_min - none
	sen->temp = 20.95f;
	load("on", xmas, pw, 2.0);
	EXPECT_FALSE(on(2));
	EXPECT_EQ(json::parse(read_file("heating/state"))["rooms"][0]["cycle_on"], 0);
	// a boost heats until its target, whatever the cycle says: also a
	// small one; at the boost target off, after it a cycle anew
	EXPECT_EQ(plugins.file_write("heating/living/boost", "30 0.2", 6), 6);
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));
	EXPECT_NE(read_file("status/heating").find("on (boost)"), std::string::npos)
		<< read_file("status/heating");
	sen->temp = 21.2f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));
	sen->temp = 21.5f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	EXPECT_EQ(plugins.file_write("heating/living/boost", "0", 1), 1);
	sen->temp = 20.0f;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));
	EXPECT_EQ(json::parse(read_file("heating/state"))["rooms"][0]["cycle_on"], 20);
	// a window ends the cycle at once
	sen->temp = 20.0f;
	load("on", xmas, pw, 2.0);
	EXPECT_TRUE(on(2));
	sen->win_open = true;
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	sen->win_open = false;
	// on again after the hold of twice the (short) open time
	for (int i = 0; i < 30 && !on(2); i++) {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		plugins.action(ACT_PERIODIC_SECOND);
	}
	EXPECT_TRUE(on(2)) << read_file("status/heating");

	// on too long: off for the pause
	sen->temp = 15.0f;
	load("on", xmas, json{ { "max_on", 0.002 }, { "pause", 1 } });
	EXPECT_TRUE(on(2));
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_FALSE(on(2));
	EXPECT_NE(read_file("status/heating").find("off (max_on)"), std::string::npos) << read_file("status/heating");

	// shadow: decides, switches nothing
	dev->data[PIO_OUT] = 0xff;
	sen->temp = 15.0f;
	load("shadow", xmas);
	EXPECT_NE(read_file("status/heating").find("living: 15.00 -> 21.00 °C, on"), std::string::npos)
		<< read_file("status/heating");
	EXPECT_FALSE(on(2));
	// the state for the web page
	json hs = json::parse(read_file("heating/state"), nullptr, false);
	ASSERT_TRUE(hs.is_object()) << read_file("heating/state");
	EXPECT_EQ(hs["mode"], "shadow");
	EXPECT_EQ(hs["day"], "weekend");
	EXPECT_EQ(hs["home"], 1);
	EXPECT_EQ(hs["controls"], json({ "heating/mode", "heating/vacation", "heating/living/boost", "heating/living/absent" }));
	ASSERT_EQ(hs["rooms"].size(), 1u);
	json hr = hs["rooms"][0];
	EXPECT_EQ(hr["name"], "living");
	EXPECT_EQ(hr["temp"], 15.0);
	EXPECT_EQ(hr["target"], 21.0);
	EXPECT_EQ(hr["why"], "profile");
	EXPECT_EQ(hr["on"], true);
	// the last zone of Thursday 12-24, a workday
	EXPECT_EQ(hr["start"], 22);
	EXPECT_EQ(hr["zones"], json::array({ json::array({ "00:00", 21 }) }));
	ASSERT_EQ(hr["relays"].size(), 2u);
	EXPECT_EQ(hr["relays"][0]["want"], true);
	// a pin without a role is not in ow.pins(): its state is not known
	EXPECT_EQ(hr["relays"][0]["on"], nullptr);
	EXPECT_EQ(hr["relays"][1]["factor"], 0.5);
	// the mode by its file, kept in the options
	EXPECT_EQ(read_file("heating/mode"), "shadow\n");
	EXPECT_LT(plugins.file_write("heating/mode", "auto", 4), 0);
	EXPECT_EQ(plugins.file_write("heating/mode", "on", 2), 2);
	EXPECT_EQ(plugins.options_of("jsengine")["heating"]["options"]["mode"], "on");
	plugins.action(ACT_PERIODIC_SECOND);
	EXPECT_TRUE(on(2));

	logger.set_level(lvl);
	plugins.cleanup();
	std::filesystem::remove_all(dir);
}

// the owSlave switched an output itself (its own button or timer): the
// register read tells it like a switch of ours, as ACT_DEV_CHANGE
TEST_F(PluginsTest, Ds2408DeviceSwitched)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";
	auto answer = [](uint8_t ls, uint8_t out, uint8_t latch) {
		const uint8_t cmd[3] = { 0xF0, 0x88, 0x00 };
		std::array<uint8_t, 10> a = { ls, out, latch, 0xff, 0x00, 0x00, 0xff, 0xff, 0, 0 };
		uint16_t crc = ~DS2482::crc16(a.data(), 8, DS2482::crc16(cmd, 3, 0));
		a[8] = crc & 0xff;
		a[9] = crc >> 8;
		return a;
	};
	ow.init();
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ow.begin();
	auto* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	uint8_t cfg1 = dev->cfg[CFG_PIN_ID + 1];
	dev->cfg[CFG_PIN_ID + 1] = CFG_OUT_LOW;
	dev->data[PIO_OUT] = 0xff;
	write_js(R"JS(
		var got = [];
		ow.file_add("js/got", 256);
		function onRead(p) { return JSON.stringify(got); }
		function onAction(code, val, data) {
			if (code == 8 && data && data.changed)
				for (const c of data.changed)
					got.push(c.pin + "=" + (c.on ? 1 : 0));
			return 0;
		}
	)JS");
	plugins.load(json{ { "jsengine", { { "script", js_path() } } } });
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// ours: pin 1 on (active low)
	EXPECT_EQ(dev->pio_set(0xFD), 0xAA);
	EXPECT_EQ(read_file("js/got"), R"(["1=1"])");
	// the device's: off, seen with the next register read
	dev->sim_reads = { answer(0xFF, 0xFF, 0x00) };
	dev->reg_read(true);
	EXPECT_EQ(read_file("js/got"), R"(["1=1","1=0"])");
	// nothing changed: nothing told
	dev->reg_read(true);
	EXPECT_EQ(read_file("js/got"), R"(["1=1","1=0"])");
	// only an input's bit: nothing either
	dev->sim_reads = { answer(0xFF, 0x7F, 0x00) };
	dev->reg_read(true);
	EXPECT_EQ(read_file("js/got"), R"(["1=1","1=0"])");

	logger.set_level(lvl);
	plugins.cleanup();
	dev->cfg[CFG_PIN_ID + 1] = cfg1;
}

/* --- hue: the lights for Alexa, as a Hue bridge --- */

static constexpr int HUE_PORT = 18093;
static constexpr int HUE_SSDP_PORT = 18094;

static std::pair<int, std::string> http_at(int port, const std::string& method,
	const std::string& path, const std::string& body = "")
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in a{};
	std::string resp;
	char buf[4096];
	ssize_t n;

	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(fd, (sockaddr*)&a, sizeof(a)) != 0) {
		close(fd);
		return { -1, "" };
	}
	std::string req = std::format("{} {} HTTP/1.1\r\nHost: localhost\r\nContent-Length: {}\r\n\r\n{}",
		method, path, body.size(), body);
	send(fd, req.data(), req.size(), MSG_NOSIGNAL);
	while ((n = recv(fd, buf, sizeof(buf), 0)) > 0)
		resp.append(buf, (size_t)n);
	close(fd);
	int status = -1;
	std::sscanf(resp.c_str(), "HTTP/1.1 %d", &status);
	size_t sep = resp.find("\r\n\r\n");
	return { status, sep == std::string::npos ? "" : resp.substr(sep + 4) };
}

// what an Echo sends to find a bridge, and the answers within 1 s
static std::vector<std::string> ssdp_search(const std::string& st)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	sockaddr_in a{};
	a.sin_family = AF_INET;
	a.sin_port = htons(HUE_SSDP_PORT);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	timeval tv{ 1, 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	std::string msg = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
		"MAN: \"ssdp:discover\"\r\nMX: 1\r\nST: " + st + "\r\n\r\n";
	sendto(fd, msg.data(), msg.size(), 0, (sockaddr*)&a, sizeof(a));
	std::vector<std::string> out;
	char buf[2048];
	ssize_t n;
	while ((n = recv(fd, buf, sizeof(buf), 0)) > 0)
		out.emplace_back(buf, (size_t)n);
	close(fd);
	return out;
}

TEST_F(PluginsTest, HueBridge)
{
	if (!std::filesystem::exists(exec_path() / "libhue.so"))
		GTEST_SKIP() << "no hue plugin";
	ow.init();
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ow.begin();
	auto* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	uint8_t cfg2 = dev->cfg[CFG_PIN_ID + 2], cfg3 = dev->cfg[CFG_PIN_ID + 3],
		cfg4 = dev->cfg[CFG_PIN_ID + 4];
	// a plain light, a dimmed one, a socket (not a light), and an input
	dev->cfg[CFG_PIN_ID + 2] = CFG_OUT_LOW;
	dev->cfg[CFG_PIN_ID + 3] = CFG_OUT_PWM;
	dev->cfg[CFG_PIN_ID + 4] = CFG_OUT_LOW;
	dev->data[PIO_OUT] = 0xff;
	std::string r2 = "pin.2/role", r3 = "pin.3/role", r4 = "pin.4/role", r5 = "pin.5/role";
	std::string n2 = "pin.2/name";
	ASSERT_EQ(dev->fs_write(r2, "light", 5), 5);
	ASSERT_EQ(dev->fs_write(n2, "Big_Hall", 8), 8);
	ASSERT_EQ(dev->fs_write(r3, "light", 5), 5);
	ASSERT_EQ(dev->fs_write(r4, "socket", 6), 6);
	ASSERT_EQ(dev->fs_write(r5, "motion", 6), 6);
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	plugins.load(json{ { "hue", { { "port", HUE_PORT }, { "ssdp_port", HUE_SSDP_PORT },
		{ "names", { { "29.0701F8FE6677F4/3", "Dimmer" } } } } } });

	// discovery: where the bridge is
	auto answers = ssdp_search("ssdp:all");
	ASSERT_EQ(answers.size(), 3u);
	EXPECT_NE(answers[0].find("LOCATION: http://127.0.0.1:" + std::to_string(HUE_PORT) + "/description.xml"),
		std::string::npos) << answers[0];
	EXPECT_NE(answers[0].find("hue-bridgeid: "), std::string::npos);
	EXPECT_EQ(ssdp_search("urn:schemas-upnp-org:device:basic:1").size(), 1u);
	EXPECT_TRUE(ssdp_search("urn:dial-multiscreen-org:service:dial:1").empty());
	auto [st, body] = http_at(HUE_PORT, "GET", "/description.xml");
	EXPECT_EQ(st, 200);
	EXPECT_NE(body.find("<modelName>Philips hue bridge 2012</modelName>"), std::string::npos);

	// pairing, the lights
	std::tie(st, body) = http_at(HUE_PORT, "POST", "/api", R"({"devicetype":"Echo"})");
	EXPECT_NE(body.find("\"success\""), std::string::npos) << body;
	std::tie(st, body) = http_at(HUE_PORT, "GET", "/api/in10d/lights");
	ASSERT_EQ(st, 200);
	json lights = json::parse(body);
	ASSERT_EQ(lights.size(), 2u) << body;
	std::string hall, dimmer;
	for (const auto& [id, l] : lights.items()) {
		if (l["name"] == "Big Hall")
			hall = id;
		if (l["name"] == "Dimmer")
			dimmer = id;
		EXPECT_EQ(l["state"]["on"], false);
		EXPECT_EQ(l["uniqueid"].get<std::string>().size(), 26u);
	}
	ASSERT_FALSE(hall.empty()) << body;
	ASSERT_FALSE(dimmer.empty()) << body;
	// the same ids every time
	EXPECT_EQ(json::parse(http_at(HUE_PORT, "GET", "/api/x/lights").second), lights);

	// "Alexa, Hall an"
	std::tie(st, body) = http_at(HUE_PORT, "PUT", "/api/in10d/lights/" + hall + "/state", R"({"on":true})");
	EXPECT_EQ(json::parse(body)[0]["success"]["/lights/" + hall + "/state/on"], true) << body;
	EXPECT_EQ(dev->data[PIO_OUT] & (1 << 2), 0);
	EXPECT_EQ(json::parse(http_at(HUE_PORT, "GET", "/api/in10d/lights/" + hall).second)["state"]["on"], true);
	http_at(HUE_PORT, "PUT", "/api/in10d/lights/" + hall + "/state", R"({"on":false})");
	EXPECT_NE(dev->data[PIO_OUT] & (1 << 2), 0);

	// "Alexa, Dimmer auf 50 Prozent": bri 127 -> level 50
	std::tie(st, body) = http_at(HUE_PORT, "PUT", "/api/in10d/lights/" + dimmer + "/state",
		R"({"on":true,"bri":127})");
	EXPECT_EQ(json::parse(body).size(), 2u) << body;
	json d = json::parse(http_at(HUE_PORT, "GET", "/api/in10d/lights/" + dimmer).second);
	EXPECT_EQ(d["state"]["on"], true) << d.dump();
	EXPECT_EQ(d["state"]["bri"], 127);
	// off and on again: the same brightness
	http_at(HUE_PORT, "PUT", "/api/in10d/lights/" + dimmer + "/state", R"({"on":false})");
	d = json::parse(http_at(HUE_PORT, "GET", "/api/in10d/lights/" + dimmer).second);
	EXPECT_EQ(d["state"]["on"], false);
	http_at(HUE_PORT, "PUT", "/api/in10d/lights/" + dimmer + "/state", R"({"on":true})");
	d = json::parse(http_at(HUE_PORT, "GET", "/api/in10d/lights/" + dimmer).second);
	EXPECT_EQ(d["state"]["bri"], 127) << d.dump();

	// unknown light, bad body
	std::tie(st, body) = http_at(HUE_PORT, "PUT", "/api/in10d/lights/1/state", R"({"on":true})");
	EXPECT_NE(body.find("\"error\""), std::string::npos);
	std::tie(st, body) = http_at(HUE_PORT, "PUT", "/api/in10d/lights/" + hall + "/state", "nope");
	EXPECT_NE(body.find("\"error\""), std::string::npos);

	// sockets too, one pin left out
	EXPECT_EQ(plugins.option_set("hue", { "roles" }, R"(["light", "socket"])"), 0);
	EXPECT_EQ(json::parse(http_at(HUE_PORT, "GET", "/api/in10d/lights").second).size(), 3u);
	EXPECT_EQ(plugins.option_set("hue", { "exclude" }, R"(["29.0701F8FE6677F4/2"])"), 0);
	EXPECT_EQ(json::parse(http_at(HUE_PORT, "GET", "/api/in10d/lights").second).size(), 2u);

	std::string status = read_file("status/hue");
	EXPECT_NE(status.find("searches 2"), std::string::npos) << status;
	EXPECT_NE(status.find("\"Dimmer\""), std::string::npos) << status;

	logger.set_level(lvl);
	plugins.cleanup();
	for (auto* r : { &r2, &r3, &r4, &r5, &n2 })
		dev->fs_write(*r, "", 0);
	dev->cfg[CFG_PIN_ID + 2] = cfg2;
	dev->cfg[CFG_PIN_ID + 3] = cfg3;
	dev->cfg[CFG_PIN_ID + 4] = cfg4;
}

/* --- alexa: speech over the Alexa web API, against a fake Amazon --- */

namespace {
class FakeAmazon {
public:
	static constexpr int PORT = 18095;
	std::mutex m;
	std::string register_body, preview_body, preview_csrf, preview_cookie;
	std::atomic<int> previews{0}, exchanges{0};

	bool start()
	{
		fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		int one = 1;
		if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
			return false;
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_port = htons(PORT);
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (::bind(fd, (sockaddr*)&a, sizeof(a)) != 0 || ::listen(fd, 8) != 0)
			return false;
		th = std::thread([this] { run(); });
		return true;
	}
	~FakeAmazon()
	{
		stop = true;
		if (fd >= 0)
			::shutdown(fd, SHUT_RDWR);
		if (th.joinable())
			th.join();
		if (fd >= 0)
			::close(fd);
	}

private:
	int fd = -1;
	std::atomic<bool> stop{false};
	std::thread th;

	static std::string header(const std::string& req, const std::string& name)
	{
		std::string low = req;
		std::transform(low.begin(), low.end(), low.begin(), ::tolower);
		size_t p = low.find("\r\n" + name + ":");
		if (p == std::string::npos)
			return "";
		p += name.size() + 3;
		std::string v = req.substr(p, req.find("\r\n", p) - p);
		v.erase(0, v.find_first_not_of(' '));
		return v;
	}

	static void reply(int c, int status, const std::string& body, const std::string& extra = "")
	{
		std::string r = "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: application/json\r\n"
			"Connection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + extra +
			"\r\n" + body;
		(void)::send(c, r.data(), r.size(), MSG_NOSIGNAL);
	}

	void run()
	{
		while (!stop) {
			int c = ::accept(fd, nullptr, nullptr);
			if (c < 0)
				return;
			timeval tv{ 2, 0 };
			setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			std::string req;
			char buf[8192];
			ssize_t n;
			size_t need = std::string::npos;
			while ((n = ::recv(c, buf, sizeof(buf), 0)) > 0) {
				req.append(buf, (size_t)n);
				size_t he = req.find("\r\n\r\n");
				if (he != std::string::npos && need == std::string::npos)
					need = he + 4 + std::strtoul(header(req, "content-length").c_str(), nullptr, 10);
				if (need != std::string::npos && req.size() >= need)
					break;
			}
			size_t he = req.find("\r\n\r\n");
			std::string body = he == std::string::npos ? "" : req.substr(he + 4);
			std::string first = req.substr(0, req.find("\r\n"));
			std::lock_guard<std::mutex> lk(m);
			if (first.find("POST /auth/register ") == 0) {
				register_body = body;
				reply(c, 200, R"({"response":{"success":{"tokens":{"bearer":{"refresh_token":"Atnr|test","access_token":"Atna|x"}}}}})");
			} else if (first.find("POST /ap/exchangetoken/cookies ") == 0) {
				exchanges++;
				bool good = body.find("source_token=Atnr%7Ctest") != std::string::npos;
				reply(c, good ? 200 : 400, good ? R"({"response":{"tokens":{"cookies":{".amazon.de":[{"Name":"session-id","Value":"s1"},{"Name":"at-acbde","Value":"a1"}]}}}})" : "{}");
			} else if (first.find("GET /api/language ") == 0) {
				reply(c, 200, "{}", "Set-Cookie: csrf=c123; Path=/; Secure\r\n");
			} else if (first.find("GET /api/devices-v2/device") == 0) {
				reply(c, 200, R"({"devices":[{"accountName":"Küche","serialNumber":"S1","deviceType":"T1","deviceOwnerCustomerId":"C1","deviceFamily":"ECHO"},)"
					R"({"accountName":"Büro","serialNumber":"S2","deviceType":"T2","deviceOwnerCustomerId":"C1","deviceFamily":"ECHO"},)"
					R"({"accountName":"Phone","serialNumber":"S3","deviceType":"T3","deviceFamily":"VOX"}]})");
			} else if (first.find("POST /api/behaviors/preview ") == 0) {
				previews++;
				preview_body = body;
				preview_csrf = header(req, "csrf");
				preview_cookie = header(req, "cookie");
				reply(c, 200, "");
			} else
				reply(c, 404, "{}");
			::close(c);
		}
	}
};
}

TEST_F(PluginsTest, AlexaSpeak)
{
	if (!std::filesystem::exists(exec_path() / "libalexa.so"))
		GTEST_SKIP() << "no alexa plugin";
	FakeAmazon amazon;
	ASSERT_TRUE(amazon.start());
	std::string base = "http://127.0.0.1:" + std::to_string(FakeAmazon::PORT);
	auto state = std::filesystem::temp_directory_path() / "in10d-alexa-test.json";
	std::filesystem::remove(state);
	json conf{ { "alexa", { { "device", "Büro" }, { "state_file", state.string() },
		{ "urls", { { "www", base }, { "alexa", base }, { "api", base }, { "login", base } } } } } };
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	plugins.load(conf);

	// not logged in: the URL to log in with, PKCE and the device as client
	std::string login;
	ASSERT_TRUE(wait_until([&] { login = read_file("alexa/login"); return login.find("/ap/signin?") != std::string::npos; }, 3000)) << login;
	EXPECT_NE(login.find("openid.oa2.client_id=device%3A"), std::string::npos);
	std::smatch m;
	ASSERT_TRUE(std::regex_search(login, m, std::regex("code_challenge=([A-Za-z0-9_-]+)")));
	std::string challenge = m[1];

	// the address the browser ends on
	std::string answer = base + "/ap/maplanding?openid.assoc_handle=x&openid.oa2.authorization_code=ANcode%2B1&openid.mode=id_res";
	EXPECT_EQ(plugins.file_write("alexa/login", answer.data(), answer.size()), (int)answer.size());
	ASSERT_TRUE(wait_until([] { return read_file("status/alexa").find("echo \"Büro\"") != std::string::npos; }, 5000))
		<< read_file("status/alexa");
	std::string st = read_file("status/alexa");
	EXPECT_NE(st.find("login yes"), std::string::npos) << st;
	EXPECT_EQ(st.find("Phone"), std::string::npos) << st;
	{
		std::lock_guard<std::mutex> lk(amazon.m);
		json reg = json::parse(amazon.register_body);
		EXPECT_EQ(reg["auth_data"]["authorization_code"], "ANcode+1");
		// the verifier sent is the one of the challenge in the URL
		std::string v = reg["auth_data"]["code_verifier"];
		unsigned char md[EVP_MAX_MD_SIZE];
		unsigned int len = 0;
		EVP_Digest(v.data(), v.size(), md, &len, EVP_sha256(), nullptr);
		std::string b64(4 * ((len + 2) / 3), '\0');
		EVP_EncodeBlock((unsigned char*)b64.data(), md, (int)len);
		b64.erase(b64.find_last_not_of("=\n") + 1);
		std::replace(b64.begin(), b64.end(), '+', '-');
		std::replace(b64.begin(), b64.end(), '/', '_');
		EXPECT_EQ(b64, challenge);
		EXPECT_EQ(reg["registration_data"]["device_type"], "A2IVLV5VM2W81");
	}
	// the login is kept, for the owner only
	ASSERT_TRUE(std::filesystem::exists(state));
	EXPECT_EQ(std::filesystem::status(state).permissions() & std::filesystem::perms::all,
		std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);

	// speak on another Echo than the default one
	auto preview = [&](int n) {
		wait_until([&] { return amazon.previews >= n; }, 5000);
		std::lock_guard<std::mutex> lk(amazon.m);
		json b = json::parse(amazon.preview_body, nullptr, false);
		return b.is_object() ? json::parse(b["sequenceJson"].get<std::string>()) : json();
	};
	std::string say = "Küche: Es sind 21.5 Grad";
	EXPECT_EQ(plugins.file_write("alexa/say", say.data(), say.size()), (int)say.size());
	json seq = preview(1);
	json node = seq["startNode"];
	EXPECT_EQ(node["type"], "Alexa.Speak") << seq.dump();
	EXPECT_EQ(node["operationPayload"]["textToSpeak"], "Es sind 21,5 Grad");
	EXPECT_EQ(node["operationPayload"]["deviceSerialNumber"], "S1");
	EXPECT_EQ(node["operationPayload"]["customerId"], "C1");
	{
		std::lock_guard<std::mutex> lk(amazon.m);
		EXPECT_EQ(amazon.preview_csrf, "c123");
		EXPECT_NE(amazon.preview_cookie.find("session-id=s1"), std::string::npos);
		EXPECT_NE(amazon.preview_cookie.find("csrf=c123"), std::string::npos);
	}
	// the default Echo, a long text in parts
	std::string longtext(300, 'a');
	longtext[120] = ' ';
	EXPECT_EQ(plugins.file_write("alexa/say", longtext.data(), longtext.size()), (int)longtext.size());
	seq = preview(2);
	EXPECT_EQ(seq["startNode"]["nodesToExecute"].size(), 2u) << seq.dump();
	EXPECT_EQ(seq["startNode"]["nodesToExecute"][0]["operationPayload"]["deviceSerialNumber"], "S2");
	// all Echos
	EXPECT_EQ(plugins.file_write("alexa/announce", "Tür offen", 10), 10);
	seq = preview(3);
	EXPECT_EQ(seq["startNode"]["type"], "AlexaAnnouncement");
	EXPECT_EQ(seq["startNode"]["operationPayload"]["target"]["devices"].size(), 2u);
	// volume
	EXPECT_EQ(plugins.file_write("alexa/volume", "Küche: 40", 10), 10);
	seq = preview(4);
	EXPECT_EQ(seq["startNode"]["type"], "Alexa.DeviceControls.Volume");
	EXPECT_EQ(seq["startNode"]["operationPayload"]["value"], 40);
	EXPECT_TRUE(wait_until([] { return read_file("status/alexa").find("sent 4 failed 0") != std::string::npos; }, 3000))
		<< read_file("status/alexa");

	// a restart: logged in from the state file, no login again
	plugins.cleanup();
	int ex = amazon.exchanges;
	plugins.load(conf);
	EXPECT_TRUE(wait_until([&] { return amazon.exchanges > ex; }, 5000));
	EXPECT_NE(read_file("alexa/login").find("logged in"), std::string::npos);

	logger.set_level(lvl);
	plugins.cleanup();
	std::filesystem::remove(state);
}

/* --- telegram: receiving and routing, against a fake Bot API --- */

namespace {
class FakeTelegram {
public:
	static constexpr int PORT = 18096;
	std::mutex m;
	std::vector<json> pending;
	std::vector<std::string> sent;
	long long last_offset = -1;
	std::atomic<int> polls{0};

	bool start()
	{
		fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		int one = 1;
		if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
			return false;
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_port = htons(PORT);
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (::bind(fd, (sockaddr*)&a, sizeof(a)) != 0 || ::listen(fd, 8) != 0)
			return false;
		th = std::thread([this] { run(); });
		return true;
	}
	~FakeTelegram()
	{
		stop = true;
		if (fd >= 0)
			::shutdown(fd, SHUT_RDWR);
		if (th.joinable())
			th.join();
		if (fd >= 0)
			::close(fd);
	}
	/* a message as Telegram delivers it */
	void push(long long chat, const std::string& text, long long age = 0)
	{
		std::lock_guard<std::mutex> lk(m);
		long long now = std::chrono::duration_cast<std::chrono::seconds>(
			std::chrono::system_clock::now().time_since_epoch()).count();
		pending.push_back({ { "update_id", ++last_id },
			{ "message", { { "message_id", last_id }, { "date", now - age },
				{ "chat", { { "id", chat }, { "type", "private" } } }, { "text", text } } } });
	}
	size_t sent_count()
	{
		std::lock_guard<std::mutex> lk(m);
		return sent.size();
	}

private:
	int fd = -1;
	long long last_id = 1000;
	std::atomic<bool> stop{false};
	std::thread th;

	void run()
	{
		while (!stop) {
			int c = ::accept(fd, nullptr, nullptr);
			if (c < 0)
				return;
			timeval tv{ 2, 0 };
			setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			std::string req;
			char buf[8192];
			ssize_t n;
			while ((n = ::recv(c, buf, sizeof(buf), 0)) > 0) {
				req.append(buf, (size_t)n);
				size_t he = req.find("\r\n\r\n");
				if (he == std::string::npos)
					continue;
				std::string low = req.substr(0, he);
				std::transform(low.begin(), low.end(), low.begin(), ::tolower);
				size_t cl = low.find("content-length:");
				size_t need = he + 4 + (cl == std::string::npos ? 0 : std::strtoul(low.c_str() + cl + 15, nullptr, 10));
				if (req.size() >= need)
					break;
			}
			std::string first = req.substr(0, req.find("\r\n"));
			std::string body;
			if (first.find("GET /botT0K/getUpdates?") == 0) {
				polls++;
				std::smatch mo;
				std::lock_guard<std::mutex> lk(m);
				if (std::regex_search(first, mo, std::regex("offset=(\\d+)")))
					last_offset = std::stoll(mo[1]);
				json res = json::array();
				for (auto& u : pending)
					if (u["update_id"].get<long long>() >= last_offset)
						res.push_back(u);
				pending.clear();
				body = json{ { "ok", true }, { "result", res } }.dump();
			} else if (first.find("POST /botT0K/sendMessage ") == 0) {
				std::lock_guard<std::mutex> lk(m);
				size_t he = req.find("\r\n\r\n");
				sent.push_back(he == std::string::npos ? "" : req.substr(he + 4));
				body = R"({"ok":true})";
			}
			std::string r = std::string("HTTP/1.1 ") + (body.empty() ? "404" : "200") +
				" X\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
				std::to_string(body.size()) + "\r\n\r\n" + body;
			(void)::send(c, r.data(), r.size(), MSG_NOSIGNAL);
			::close(c);
			// an empty long poll: not at full speed
			if (body.find("\"result\":[]") != std::string::npos)
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
	}
};
}

TEST_F(PluginsTest, TelegramReceive)
{
	if (!std::filesystem::exists(exec_path() / "libtelegram.so"))
		GTEST_SKIP() << "no telegram plugin";
	FakeTelegram tg;
	ASSERT_TRUE(tg.start());
	std::string base = "http://127.0.0.1:" + std::to_string(FakeTelegram::PORT);
	json conf{ { "example", json::object() },
		{ "telegram", { { "token", "T0K" }, { "chat_id", 42 }, { "receive", true }, { "api", base },
			{ "min_interval_ms", 0 }, { "default", "example/echo" },
			{ "routes", { { "E", "example/echo" },
				{ "x", { { "file", "example/echo" }, { "value", "fixed" } } },
				{ "bad", "nope/file" } } } } } };
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	plugins.load(conf);
	ASSERT_TRUE(wait_until([&] { return tg.polls > 0; }, 3000));

	// delivered by the poller, written by the next periodic action
	auto routed_to_echo = [&](const std::string& want) {
		return wait_until([&] {
			plugins.action(ACT_PERIODIC_SECOND);
			return read_file("example/echo") == want;
		}, 3000);
	};
	tg.push(42, "/E@in10d_bot hallo");
	EXPECT_TRUE(routed_to_echo("hallo")) << read_file("example/echo");
	tg.push(42, "x what ever");
	EXPECT_TRUE(routed_to_echo("fixed")) << read_file("example/echo");
	// no route: the whole text to the default
	tg.push(42, "Essen ist fertig");
	EXPECT_TRUE(routed_to_echo("Essen ist fertig")) << read_file("example/echo");

	// another chat and a message from before a restart: ignored
	tg.push(7, "e stranger");
	tg.push(42, "e too old", 3600);
	tg.push(42, "e last");
	EXPECT_TRUE(routed_to_echo("last")) << read_file("example/echo");
	std::string st = read_file("telegram/send");
	EXPECT_NE(st.find("received 4 routed 4 ignored 2"), std::string::npos) << st;
	{
		std::lock_guard<std::mutex> lk(tg.m);
		// what was taken is confirmed with the next offset
		EXPECT_GE(tg.last_offset, 1006);
	}

	// a failing write and the help are answered in the chat
	tg.push(42, "bad x");
	EXPECT_TRUE(wait_until([&] { plugins.action(ACT_PERIODIC_SECOND); return tg.sent_count() >= 1; }, 3000));
	tg.push(42, "?");
	EXPECT_TRUE(wait_until([&] { plugins.action(ACT_PERIODIC_SECOND); return tg.sent_count() >= 2; }, 3000));
	{
		std::lock_guard<std::mutex> lk(tg.m);
		ASSERT_EQ(tg.sent.size(), 2u);
		EXPECT_NE(tg.sent[0].find("nope%2Ffile"), std::string::npos) << tg.sent[0];
		EXPECT_NE(tg.sent[1].find("e%20-%3E%20example%2Fecho"), std::string::npos) << tg.sent[1];
		EXPECT_NE(tg.sent[1].find("chat_id=42"), std::string::npos) << tg.sent[1];
	}

	logger.set_level(lvl);
	plugins.cleanup();
}

// the Logs tab: daily reports from a directory, the journal from
// journalctl (here a script that prints its arguments)
TEST_F(PluginsTest, WebLogs)
{
	if (!web_available())
		GTEST_SKIP() << "no web plugin";
	auto dir = std::filesystem::temp_directory_path() / "in10d-web-logs";
	std::filesystem::remove_all(dir);
	std::filesystem::create_directories(dir / "reports");
	std::ofstream(dir / "reports" / "2026-12-09.txt") << "old report\n";
	std::ofstream(dir / "reports" / "2026-12-10.txt") << "IN10d Summary 2026-12-10\n\nall fine\n";
	std::ofstream(dir / "reports" / "notes.txt") << "not a report\n";
	auto jc = dir / "journalctl";
	std::ofstream(jc) << "#!/bin/sh\necho \"args: $*\"\necho 'Dec 10 in10dfs[1]: line'\n";
	std::filesystem::permissions(jc, std::filesystem::perms::owner_all);

	json conf{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" },
		{ "reports", (dir / "reports").string() }, { "journalctl", jc.string() } } } };
	plugins.load(conf);

	auto [st, body] = http("GET", "/api/logs");
	ASSERT_EQ(st, 200);
	EXPECT_EQ(json::parse(body)["reports"], json({ "2026-12-10", "2026-12-09" })) << body;
	// the newest by default, or one by date
	std::tie(st, body) = http("GET", "/api/logs/report");
	EXPECT_EQ(st, 200);
	EXPECT_EQ(body, "IN10d Summary 2026-12-10\n\nall fine\n");
	std::tie(st, body) = http("GET", "/api/logs/report/2026-12-09");
	EXPECT_EQ(body, "old report\n");
	EXPECT_EQ(http("GET", "/api/logs/report/2026-12-01").first, 404);
	EXPECT_EQ(http("GET", "/api/logs/report/..%2Fx").first, 400);
	EXPECT_EQ(http("GET", "/api/logs/report/notes").first, 400);

	std::tie(st, body) = http("GET", "/api/logs/journal/yesterday");
	EXPECT_EQ(st, 200);
	EXPECT_EQ(body, "args: --no-pager -o short-iso --since yesterday --until today\nDec 10 in10dfs[1]: line\n");
	std::tie(st, body) = http("GET", "/api/logs/journal/today");
	EXPECT_EQ(body, "args: --no-pager -o short-iso --since today\nDec 10 in10dfs[1]: line\n");
	EXPECT_EQ(http("GET", "/api/logs/journal/last-week").first, 404);

	// no journalctl
	conf["web"]["journalctl"] = (dir / "missing").string();
	plugins.cleanup();
	plugins.load(conf);
	EXPECT_EQ(http("GET", "/api/logs/journal/today").first, 503);
	// switched off
	conf["web"]["logs"] = false;
	plugins.cleanup();
	plugins.load(conf);
	EXPECT_EQ(http("GET", "/api/logs").first, 404);
	EXPECT_EQ(http("GET", "/api/logs/report").first, 404);

	plugins.cleanup();
	std::filesystem::remove_all(dir);
}

/* A fake InfluxDB 1.x: "database not found" until the database is made,
   then takes every write */
class FakeInflux {
public:
	static constexpr int PORT = 18097;
	std::mutex m;
	std::string writes, queries, last_query_line;
	// the answer to a GET /query (the web plugin's sparklines)
	std::string select_reply;
	std::atomic<int> selects{0};
	std::atomic<bool> db_made{false};

	bool start()
	{
		fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		int one = 1;
		if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
			return false;
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_port = htons(PORT);
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (::bind(fd, (sockaddr*)&a, sizeof(a)) != 0 || ::listen(fd, 8) != 0)
			return false;
		th = std::thread([this] { run(); });
		return true;
	}
	~FakeInflux()
	{
		stop = true;
		if (fd >= 0)
			::shutdown(fd, SHUT_RDWR);
		if (th.joinable())
			th.join();
		if (fd >= 0)
			::close(fd);
	}
	std::string got()
	{
		std::lock_guard<std::mutex> lk(m);
		return writes;
	}

private:
	int fd = -1;
	std::atomic<bool> stop{false};
	std::thread th;

	static void reply(int c, int status, const std::string& body)
	{
		std::string r = "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: application/json\r\n"
			"Connection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
		(void)::send(c, r.data(), r.size(), MSG_NOSIGNAL);
	}

	void run()
	{
		while (!stop) {
			int c = ::accept(fd, nullptr, nullptr);
			if (c < 0)
				return;
			timeval tv{ 2, 0 };
			setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			std::string req;
			char buf[8192];
			ssize_t n;
			size_t need = std::string::npos;
			while ((n = ::recv(c, buf, sizeof(buf), 0)) > 0) {
				req.append(buf, (size_t)n);
				size_t he = req.find("\r\n\r\n");
				if (he != std::string::npos && need == std::string::npos) {
					std::string low = req.substr(0, he);
					std::transform(low.begin(), low.end(), low.begin(), ::tolower);
					size_t p = low.find("content-length:");
					need = he + 4 + (p == std::string::npos ? 0 : std::strtoul(low.c_str() + p + 15, nullptr, 10));
				}
				if (need != std::string::npos && req.size() >= need)
					break;
			}
			size_t he = req.find("\r\n\r\n");
			std::string body = he == std::string::npos ? "" : req.substr(he + 4);
			std::string first = req.substr(0, req.find("\r\n"));
			std::lock_guard<std::mutex> lk(m);
			if (first.find("GET /query?") == 0) {
				last_query_line = first;
				selects++;
				reply(c, 200, select_reply);
			} else if (first.find("POST /query ") == 0) {
				queries += body + "\n";
				db_made = true;
				reply(c, 200, R"({"results":[{"statement_id":0}]})");
			} else if (first.find("POST /write?db=in10d&precision=ms ") == 0) {
				if (!db_made) {
					reply(c, 404, R"({"error":"database not found: \"in10d\""})");
				} else {
					writes += body;
					reply(c, 204, "");
				}
			} else
				reply(c, 404, "{}");
			::close(c);
		}
	}
};

/* every event line and point to the plugins (ACT_EVENT), and from there
   into an InfluxDB, the database made when missing */
TEST_F(PluginsTest, WebHistory)
{
	if (!web_available())
		GTEST_SKIP() << "no web plugin";
	FakeInflux db;
	ASSERT_TRUE(db.start());
	int64_t step = 30 * 60 * 1000;
	int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count();
	int64_t cur = now / step * step;
	// 250 Wh in the step an hour ago: 500 W; a sensor two steps ago
	db.select_reply = json{ { "results", json::array({
		{ { "statement_id", 0 }, { "series", json::array({ { { "name", "meter" },
			{ "columns", { "time", "non_negative_difference" } },
			{ "values", json::array({ json::array({ cur - 2 * step, 250 }), json::array({ cur - 100 * step, 9 }) }) } } }) } },
		{ { "statement_id", 1 }, { "series", json::array({ { { "name", "temp" }, { "tags", { { "dev", "wohnzimmer" } } },
			{ "columns", { "time", "mean" } },
			{ "values", json::array({ json::array({ cur - 3 * step, 20.849 }) }) } } }) } } }) } }.dump();
	json conf{ { "web", { { "port", WEB_PORT }, { "bind", "127.0.0.1" },
		{ "influx", "http://127.0.0.1:" + std::to_string(FakeInflux::PORT) } } } };
	plugins.load(conf);

	auto [st, body] = http("GET", "/api/history");
	ASSERT_EQ(st, 200) << body;
	json h = json::parse(body, nullptr, false);
	ASSERT_TRUE(h.is_object()) << body;
	EXPECT_EQ(h["step"], step);
	ASSERT_EQ(h["power"].size(), 48u) << body;
	EXPECT_EQ(h["power"][45], 500) << body;
	EXPECT_TRUE(h["power"][44].is_null()) << body;
	ASSERT_TRUE(h["temps"].contains("wohnzimmer")) << body;
	EXPECT_DOUBLE_EQ(h["temps"]["wohnzimmer"][44].get<double>(), 20.8) << body;
	{
		std::lock_guard<std::mutex> lk(db.m);
		EXPECT_NE(db.last_query_line.find("GET /query?db=in10d&epoch=ms&q=SELECT"), std::string::npos)
			<< db.last_query_line;
	}
	// asked again within 5 min: from the cache
	EXPECT_EQ(http("GET", "/api/history").first, 200);
	EXPECT_EQ(db.selects.load(), 1);

	// none without an InfluxDB, a bad URL is no request
	plugins.cleanup();
	conf["web"]["influx"] = "";
	plugins.load(conf);
	EXPECT_EQ(http("GET", "/api/history").first, 404);
	plugins.cleanup();
	conf["web"]["influx"] = "ftp://x";
	plugins.load(conf);
	EXPECT_EQ(http("GET", "/api/history").first, 500);
	// an InfluxDB that does not answer
	plugins.cleanup();
	conf["web"]["influx"] = "http://127.0.0.1:1";
	plugins.load(conf);
	EXPECT_EQ(http("GET", "/api/history").first, 502);
	plugins.cleanup();
}

TEST_F(PluginsTest, InfluxWrite)
{
	if (!std::filesystem::exists(exec_path() / "libinflux.so"))
		GTEST_SKIP() << "built without libcurl";
	FakeInflux db;
	ASSERT_TRUE(db.start());

	plugins.load(json{ { "influx", { { "url", "http://127.0.0.1:" + std::to_string(FakeInflux::PORT) },
		{ "interval", 1 }, { "kinds", json::array() }, { "skip", { "input" } } } } });
	logger.set_event_sink([](const std::string& line, bool logged) { plugins.event_push(line, logged); });
	LogLevel lvl = logger.get_level();
	// the plugins get the events also when the log does not show them
	logger.set_level(LogLevel::NONE);
	logger.event("temp dev=Büro room=buero val=20.5");
	logger.point("meter dev=control w=230 total=100");
	logger.event("output role=light room=wohnzimmer name=\"Küche Tisch\" dev=x pin=1 on=1");
	logger.event("window room=wohnzimmer dev=wohnzimmer open=1 hum=50>33");
	logger.event("input role=button room=hall name=sensed.3 dev=y pin=3 press=short level=1");
	logger.event("scene tv on");
	logger.event("heating room=living phase=off minutes=5 reached=-");
	logger.set_level(lvl);
	EXPECT_EQ(plugins.events_deliver(), 7u);

	std::string w;
	for (int i = 0; i < 100 && (w = db.got()).find("scene") == std::string::npos; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	logger.set_event_sink(nullptr);
	EXPECT_TRUE(db.db_made);
	{
		std::lock_guard<std::mutex> lk(db.m);
		EXPECT_NE(db.queries.find("q=CREATE%20DATABASE%20%22in10d%22"), std::string::npos) << db.queries;
	}
	EXPECT_NE(w.find("temp,dev=Büro,room=buero val=20.5 "), std::string::npos) << w;
	EXPECT_NE(w.find("meter,dev=control w=230,total=100 "), std::string::npos) << w;
	EXPECT_NE(w.find("output,role=light,room=wohnzimmer,name=Küche\\ Tisch,dev=x,pin=1 on=1 "), std::string::npos) << w;
	// not a number: a string field
	EXPECT_NE(w.find("window,room=wohnzimmer,dev=wohnzimmer open=1,hum=\"50>33\" "), std::string::npos) << w;
	// without key=value: counted
	EXPECT_NE(w.find("scene n=1 "), std::string::npos) << w;
	// "-" is no value: left out, not a string
	EXPECT_NE(w.find("heating,room=living,phase=off minutes=5 "), std::string::npos) << w;
	// skipped
	EXPECT_EQ(w.find("input"), std::string::npos) << w;
	// the time it happened, ms
	size_t p = w.find("temp,");
	std::string ts = w.substr(w.find(' ', w.find(' ', p) + 1) + 1, 13);
	auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count();
	EXPECT_LT(std::llabs(std::stoll(ts) - now), 60000) << ts;

	// the fake has the lines before the plugin has its answer: wait
	char buf[512] = {};
	for (int i = 0; i < 50; i++) {
		std::memset(buf, 0, sizeof(buf));
		ASSERT_GT(plugins.file_read("status/influx", buf, sizeof(buf) - 1), 0);
		if (std::string(buf).find("sent 6 ") != std::string::npos)
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	EXPECT_NE(std::string(buf).find("sent 6 waiting 0 dropped 0"), std::string::npos) << buf;
	plugins.cleanup();

	// the defaults: the power and the temperatures only
	{
		std::lock_guard<std::mutex> lk(db.m);
		db.writes.clear();
	}
	plugins.load(json{ { "influx", { { "url", "http://127.0.0.1:" + std::to_string(FakeInflux::PORT) },
		{ "interval", 1 } } } });
	logger.set_event_sink([](const std::string& line, bool logged) { plugins.event_push(line, logged); });
	logger.set_level(LogLevel::NONE);
	logger.event("output role=light room=wohnzimmer name=Bild dev=x pin=0 on=1");
	logger.event("power hour=13 wh=420 total=100");
	logger.event("temp dev=Bad val=21.5");
	logger.set_level(lvl);
	plugins.events_deliver();
	for (int i = 0; i < 100 && (w = db.got()).find("temp") == std::string::npos; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	logger.set_event_sink(nullptr);
	EXPECT_NE(w.find("power hour=13,wh=420,total=100 "), std::string::npos) << w;
	EXPECT_NE(w.find("temp,dev=Bad val=21.5 "), std::string::npos) << w;
	EXPECT_EQ(w.find("output"), std::string::npos) << w;
	plugins.cleanup();
}

/* loads.js: the devices from the meter impulses alone. A simulated
   night and morning: a base of 90 W, the fridge (+70 W, 10 min) five
   times, the kettle, the dishwasher (two heating phases with its pump
   between) and a device of 700 W no pattern knows */
TEST_F(PluginsTest, LoadsScript)
{
	if (!jsengine_available())
		GTEST_SKIP() << "built without quickjs";
	std::string script = (std::filesystem::current_path() / "plugin/loads.js").string();
	plugins.load(json{ { "jsengine", { { "scripts", json::array({ { { "path", script } } }) } } } });
	plugins.action(ACT_INITIALIZED);
	plugins.action(ACT_READY);
	std::vector<std::string> events;
	std::mutex em;
	logger.set_event_sink([&](const std::string& line, bool logged) {
		std::lock_guard<std::mutex> lk(em);
		if (logged)
			events.push_back(line);
	});
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	auto at = [](int day, int h, int m) {
		std::tm tm{};
		tm.tm_year = 2026 - 1900;
		tm.tm_mon = 11;
		tm.tm_mday = day;
		tm.tm_hour = h;
		tm.tm_min = m;
		tm.tm_isdst = -1;
		return (int64_t)std::mktime(&tm);
	};
	struct On { int64_t from, to; double w; };
	std::vector<On> on = {
		{ at(20, 6, 10), at(20, 6, 20), 70 }, { at(20, 6, 40), at(20, 6, 50), 70 },
		{ at(20, 7, 20), at(20, 7, 30), 70 }, { at(20, 10, 40), at(20, 10, 50), 70 },
		{ at(20, 11, 10), at(20, 11, 20), 70 },
		{ at(20, 7, 0), at(20, 7, 3), 2000 },					// kettle
		{ at(20, 8, 0), at(20, 8, 15), 2000 },					// dishwasher
		{ at(20, 8, 15), at(20, 8, 50), 200 },
		{ at(20, 8, 50), at(20, 9, 5), 2000 },
		{ at(20, 9, 40), at(20, 10, 0), 700 },					// unknown
	};
	double wh = 0;
	long total = 1000000;
	// in steps of 0.1 s, as the meter's impulses come at any time
	auto simulate = [&](int64_t from, int64_t to) {
	for (int64_t ds = from * 10; ds < to * 10; ds++) {
		int64_t t = ds / 10;
		double w = 90;
		for (const auto& o : on)
			if (t >= o.from && t < o.to)
				w += o.w;
		wh += w / 36000;
		if (wh >= 2) {
			wh -= 2;
			total += 2;
			json d{ { "line", "meter dev=control w=0 total=" + std::to_string(total) },
				// read up to 150 ms late or early, as the alarm handling does
				{ "kind", "meter" }, { "ts", ds * 100 + (total * 7919 % 301) - 150 }, { "logged", false } };
			plugins.action(ACT_EVENT, 0, &d);
		}
		if (ds % 6000 == 0)
			plugins.events_deliver();
	}
	};
	simulate(at(19, 23, 40), at(20, 8, 30));
	// between the dishwasher's heating phases: told as running
	char wb[4096] = {};
	ASSERT_GT(plugins.file_read("web/loads", wb, sizeof(wb) - 1), 0);
	EXPECT_NE(std::string(wb).find("dishwasher?"), std::string::npos) << wb;
	simulate(at(20, 8, 30), at(20, 8, 55));
	std::memset(wb, 0, sizeof(wb));
	ASSERT_GT(plugins.file_read("web/loads", wb, sizeof(wb) - 1), 0);
	EXPECT_NE(std::string(wb).find("dishwasher, 2nd heating"), std::string::npos) << wb;
	simulate(at(20, 8, 55), at(20, 11, 40));

	// naming the unknown run learns it: the next such run is told by name
	char lb[1024] = {};
	EXPECT_EQ(plugins.file_write("loads/label", "foo bar baz", 11), -EINVAL);
	EXPECT_EQ(plugins.file_write("loads/label", "hairdryer", 9), 9);
	ASSERT_GT(plugins.file_read("loads/label", lb, sizeof(lb) - 1), 0);
	EXPECT_NE(std::string(lb).find("hairdryer: "), std::string::npos) << lb;
	on.push_back({ at(20, 12, 0), at(20, 12, 15), 700 });
	simulate(at(20, 11, 40), at(20, 12, 40));
	// forgetting an own device
	EXPECT_EQ(plugins.file_write("loads/label", "-nothing", 8), -EINVAL);
	EXPECT_EQ(plugins.file_write("loads/label", "-hairdryer", 10), 10);
	std::memset(lb, 0, sizeof(lb));
	ASSERT_GT(plugins.file_read("loads/label", lb, sizeof(lb) - 1), 0);
	EXPECT_EQ(std::string(lb).find("hairdryer: "), std::string::npos) << lb;

	// the oven: heats up for 12 min, then switches on and off; neither a
	// dishwasher nor kettles
	on.push_back({ at(20, 13, 0), at(20, 13, 12), 2500 });
	for (int64_t t = at(20, 13, 12); t < at(20, 13, 45); t += 120)
		on.push_back({ t, t + 50, 2500 });
	simulate(at(20, 12, 40), at(20, 13, 30));
	std::memset(wb, 0, sizeof(wb));
	ASSERT_GT(plugins.file_read("web/loads", wb, sizeof(wb) - 1), 0);
	EXPECT_NE(std::string(wb).find("oven"), std::string::npos) << wb;
	EXPECT_EQ(std::string(wb).find("▶ dishwasher"), std::string::npos) << wb;
	simulate(at(20, 13, 30), at(20, 14, 20));
	// a label by a time near the start; an error is told on reading
	EXPECT_EQ(plugins.file_write("loads/label", "ofen 11:00", 10), -EINVAL);
	std::memset(lb, 0, sizeof(lb));
	ASSERT_GT(plugins.file_read("loads/label", lb, sizeof(lb) - 1), 0);
	EXPECT_NE(std::string(lb).find("no run started within 5 min of 11:00"), std::string::npos) << lb;
	EXPECT_EQ(plugins.file_write("loads/label", "Ofen 13:02", 10), 10);

	// named while still on: told by that name once off, and learned
	on.push_back({ at(20, 14, 30), at(20, 14, 50), 600 });
	simulate(at(20, 14, 20), at(20, 14, 40));
	EXPECT_EQ(plugins.file_write("loads/label", "staubsauger 14:31", 17), 17);
	std::memset(wb, 0, sizeof(wb));
	ASSERT_GT(plugins.file_read("web/loads", wb, sizeof(wb) - 1), 0);
	EXPECT_NE(std::string(wb).find("▶ staubsauger"), std::string::npos) << wb;
	simulate(at(20, 14, 40), at(20, 15, 10));
	std::memset(lb, 0, sizeof(lb));
	ASSERT_GT(plugins.file_read("loads/label", lb, sizeof(lb) - 1), 0);
	EXPECT_NE(std::string(lb).find("staubsauger: "), std::string::npos) << lb;
	logger.set_level(lvl);
	logger.set_event_sink(nullptr);

	std::string all;
	for (const auto& e : events)
		all += e + "\n";
	auto count = [&](const std::string& s) {
		size_t n = 0;
		for (size_t p = all.find(s); p != std::string::npos; p = all.find(s, p + 1))
			n++;
		return n;
	};
	EXPECT_EQ(count("load name=kettle start=07:0"), 1u) << all;
	EXPECT_EQ(count("load name=dishwasher start=08:0"), 1u) << all;
	EXPECT_NE(all.find(" phases=2"), std::string::npos) << all;
	EXPECT_EQ(count("load name=unknown start=09:4"), 1u) << all;
	EXPECT_EQ(count("load label=hairdryer start=09:4"), 1u) << all;
	EXPECT_EQ(count("load name=hairdryer start=12:0"), 1u) << all;
	EXPECT_EQ(count("load name=oven start=13:0"), 1u) << all;
	EXPECT_EQ(count("load label=ofen start=13:0"), 1u) << all;
	EXPECT_EQ(count("load label=staubsauger start=14:3"), 1u) << all;
	EXPECT_EQ(count("load name=staubsauger start=14:3"), 1u) << all;
	EXPECT_EQ(count("load name=kettle"), 1u) << all;
	EXPECT_EQ(count("load name=dishwasher"), 1u) << all;
	EXPECT_EQ(count("load name=unknown start=12:"), 0u) << all;
	EXPECT_EQ(count("load name=heater"), 0u) << all;
	EXPECT_EQ(count("loads day=2026-12-19 "), 1u) << all;
	// the kettle's power
	size_t k = all.find("load name=kettle");
	ASSERT_NE(k, std::string::npos);
	int kw = std::atoi(all.c_str() + all.find(" w=", k) + 3);
	EXPECT_NEAR(kw, 2000, 200) << all;

	char buf[4096] = {};
	ASSERT_GT(plugins.file_read("status/loads", buf, sizeof(buf) - 1), 0);
	std::string st = buf;
	size_t b = st.find(", base ");
	ASSERT_NE(b, std::string::npos) << st;
	EXPECT_NEAR(std::atoi(st.c_str() + b + 7), 90, 5) << st;
	EXPECT_NE(st.find("fridge 5x"), std::string::npos) << st;
	plugins.cleanup();
}
