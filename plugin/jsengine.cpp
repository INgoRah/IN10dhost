/*
 * QuickJS scripting plugin.
 *
 * Loads the .js files listed under the "scripts" key of its plugin
 * config (or the one under "script") and forwards every ActionEvent to
 * a global onAction(code, val, data) function in each, in the order of
 * the list, adding up what they return. data is the event payload as a
 * plain JS object, or null when the action carries none.
 *
 *   "jsengine": { "scripts": [ "/opt/lib/in10dfs/a.js", "/opt/lib/in10dfs/b.js" ] }
 *
 * Every script runs in a context of its own: they do not see each
 * other's globals, so each can define its own onAction, onRead and
 * onWrite, and a script that fails to load or throws leaves the others
 * running.
 *
 * Scripts reach the 1-Wire devices through the global "ow" object:
 *   ow.log(msg)              write to the daemon log
 *   ow.pio_set(rom, pio)     drive all ds2408 PIOs at once (raw output
 *                            latch byte), returns true on success
 *   ow.pin_switch(rom, pin, state[, level])
 *                            switch one ds2408 pin, state is ow.ON,
 *                            ow.OFF or ow.TOGGLE; a PWM pin takes level
 *   ow.level_set(rom, pin, level)
 *                            set a ds2408 PWM pin to level (0 = off)
 *   ow.brightness_set(rom, value)
 *                            hand a ds2408 the current brightness, for
 *                            devices without a light sensor of their own
 *   ow.threshold_set(rom, value)
 *                            brightness above which a ds2408 does not
 *                            switch its timed lights
 *   ow.extport_set(rom, ddr, port)
 *                            set the extended port of a ds2408
 *                            (experimental, owSlave PORTC/DDRC)
 *                            all five return true on success
 *   ow.sleep(ms)             wait 0..100 ms, e.g. for a pulse; counts
 *                            towards the callback's time limit
 *   ow.temp(rom)             read a ds1820 temperature, null if not one
 *   ow.temps()               every temperature sensor as last read, no
 *                            bus access: [{rom, name, room, temp (null
 *                            without a good reading), hum (null without
 *                            one), stale, window}, ...]
 *   ow.volt(rom, channel)    read a cached ds2450 voltage
 *   ow.pins([role])          the pins with that role ("light", ...), or
 *                            with any role: [{rom, pin, name, role,
 *                            room, output, on}, ...]
 *   ow.role_switch(role, on) switch every output with that role on or
 *                            off, true when all of them switched
 *   ow.dark_set(dark[, room])
 *                            the astro flag of the switches: true from
 *                            sunset to sunrise (switches added "dark");
 *                            with a room (lower case, see /rooms) that
 *                            room's own flag
 *   ow.dark_clear(room)      the room follows the astro flag again
 *   ow.is_dark([room])       the flag in effect, for a room its own or
 *                            else the astro flag
 *   ow.file_add(path, size)  add a file to the file system, e.g.
 *                            "status/my_stuff" (see IPluginFiles),
 *                            true when it could be added
 *   ow.file_remove(path)     and remove it again
 *   ow.http_get(url, cb)     fetch an http(s) URL in the background,
 *                            cb(status, body) is called with the HTTP
 *                            status (0 and the error text when it
 *                            failed) on one of the next events, within
 *                            about a second of the answer. true when it
 *                            was queued, false when too many are pending
 *                            or built without libcurl. A reload of the
 *                            script drops its pending callbacks.
 *   ow.http_post(url, body, opts, cb)
 *                            the same as a POST of body; opts (may be
 *                            null): headers ["Name: value", ...], user
 *                            and password (basic or digest, as the
 *                            server asks), e.g. for SOAP (fritzbox.js)
 *   ow.file_read(path)       a file of any plugin, e.g. "fritzbox/home",
 *                            as text (at most 16 KB); null when there is
 *                            none or it cannot be read, also for one of
 *                            the calling script itself
 *   ow.file_write(path, data) write data (as text) to a file of any
 *                            plugin, e.g. ow.file_write("alexa/announce",
 *                            "Post ist da"); true when it was taken,
 *                            false also for a file of the calling script
 *   ow.config_set(key, value)
 *                            set an option of this script (a JSON value;
 *                            undefined removes it), seen by ow.config()
 *                            at once and saved with the config - how a
 *                            script keeps a setting over a restart
 *   ow.probe(ip, ports, cb)  is an IPv4 address there: an ICMP echo and
 *                            a TCP connect to each of ports (null:
 *                            62078, the iPhone's, which answers asleep
 *                            too); a reply or a refused connection is
 *                            there. cb(1, "icmp"|"tcp") or cb(0, "")
 *                            after at most PROBE_TIMEOUT_MS. Without
 *                            libcurl too.
 *
 * Reading one of these files calls onRead(path) in the script, what it
 * returns is the file's content (null or undefined: not readable).
 * Writing calls onWrite(path, data) with the written text, returning
 * false refuses it; without onWrite the files are read only. A reload
 * of the script drops its files, the new version adds its own.
 *
 * A script is reloaded on its own when its file changes on disk: every
 * event first compares the file's modification time, and on a change
 * its contents, with what was last loaded; the other scripts keep
 * running untouched. ACT_PERIODIC_SECOND arrives
 * every second, so an edit is live within about a second. A reload
 * starts the script from a clean global object, like loading it anew.
 *
 * Scripts can be added and stopped at runtime:
 *   echo /opt/lib/in10dfs/weather.js > settings/plugins/jsengine/add
 *   rmdir settings/plugins/jsengine/weather
 * A new one gets ACT_INITIALIZED and ACT_READY like a reloaded one.
 *
 * rom is the dotted string form ("29.0200FDFF6677F8") that the event
 * payloads also carry - JS numbers cannot hold a 64 bit rom code
 * exactly, so the string is the only safe round trip.
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <format>
#include <optional>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "plugin.h"
#include "interface/ds2408.h"
#include "interface/ds1820.h"
#include "interface/ds2450.h"

#include <quickjs.h>
#ifdef JS_HTTP
#include <curl/curl.h>
#endif

/* how long one script callback may run before it is interrupted */
#define SCRIPT_TIMEOUT_MS 200
/* an ow.http_get()/http_post() callback: it may parse an answer of up
   to HTTP_MAX_BODY, e.g. a FRITZ!Box host list, on a slow board */
#define HTTP_CB_TIMEOUT_MS 1000
/* events that came in while a script ran, delivered after it */
#define MAX_DEFERRED 32
/* the longest ow.sleep(), well within SCRIPT_TIMEOUT_MS */
#define SCRIPT_SLEEP_MAX_MS 100
/* ow.http_get(): the whole request, the largest answer kept, how many
   may wait for an answer over all scripts */
#define HTTP_TIMEOUT_S 15
#define HTTP_MAX_BODY (512 * 1024)
#define HTTP_MAX_PENDING 8
/* ow.probe(): how long to wait for an answer */
#define PROBE_TIMEOUT_MS 1500
#define PROBE_MAX_PORTS 4
/* the file below settings/plugins/jsengine/ that adds a script */
#define ADD_FILE "add"

class JsEngine : public Plugin {
private:
	ILogger* logger;
	IDevices* devices;
	JSRuntime* rt;
	/* One script file, run in a context of its own: scripts do not see
	   each other's globals, and each is loaded and reloaded on its own */
	struct Script {
		JsEngine* engine;
		std::string path;
		JSContext* ctx = nullptr;
		/* contents as last loaded, so a reload with an unedited file
		   is a no-op instead of wiping the script's state */
		uint64_t hash = 0;
		/* modification time as last loaded, so most events only cost a
		   stat() rather than hashing the file */
		std::filesystem::file_time_type mtime{};
		/* the files it added, dropped when it is reloaded */
		std::set<std::string> files;
		/* its settings, from the config; read with ow.config(), shown
		   and edited below settings/plugins/jsengine/<name>/options */
		json options = json::object();
		/* what its options are, its OPTIONS (see Plugin::options_schema()),
		   null without */
		json schema;
		/* the callbacks of its ow.http_get() calls by request id, freed
		   with the context */
		std::map<uint64_t, JSValue> http_cb;
		/* inside one of its callbacks: not to be called again */
		int busy = 0;
	};
	/* in the order of the config, which is the order events reach them;
	   by pointer, each context's opaque points at its Script */
	std::vector<std::unique_ptr<Script>> scripts;
	/* ACT_INITIALIZED and ACT_READY as far as they came, in order: a
	   script reloaded later gets them again, see replay() */
	std::vector<int> seen;
	/* QuickJS is single threaded, but action() is reached both from the
	   FUSE threads and from the background poll worker */
	std::recursive_mutex mtx;
	/* a script that drives a PIO from its ACT_DEV_CHANGE handler would
	   otherwise re-enter through ds2408::pio_set() without end */
	int depth;
	/* actions that arrived while a script ran (it switched a PIO, the
	   device reported the change back at once): they go to the scripts
	   right after it returned */
	struct Deferred {
		int code;
		int val;
		std::optional<json> data;
	};
	std::deque<Deferred> deferred;
	/* in ow.file_read()/ow.file_write(): another script's onRead() or
	   onWrite() may run nested */
	bool nested_call = false;
	std::chrono::steady_clock::time_point deadline;

	/* ow.http_get(): the requests go to a thread of its own, the answers
	   come back to the scripts in action(), under mtx like everything
	   else that runs script code */
	struct HttpReq {
		uint64_t id;
		std::string url;
		bool post = false;
		/* ow.probe(): url is the address */
		bool probe = false;
		std::vector<int> ports;
		std::string body;
		std::vector<std::string> headers;
		std::string user, password;
	};
	struct HttpRes {
		uint64_t id;
		long status;
		std::string body;
		/* what was asked, for the log: the URL without its query */
		std::string what;
	};
	std::mutex http_mtx;
	std::condition_variable http_cv;
	std::deque<HttpReq> http_queue;
	std::vector<HttpRes> http_done;
	std::thread http_thread;
	std::atomic<bool> http_stop{false};
	uint64_t http_next = 1;
	bool curl_ready = false;

	static Script* script_of(JSContext* ctx)
	{
		return (Script*)JS_GetContextOpaque(ctx);
	}

	static JsEngine* engine_of(JSContext* ctx)
	{
		Script* sc = script_of(ctx);

		return sc ? sc->engine : nullptr;
	}

	static uint64_t rom_to_code(const char* rom)
	{
		std::string s(rom ? rom : "");
		size_t dot = s.find('.');
		if (dot != std::string::npos)
			s.erase(dot, 1);
		return std::strtoull(s.c_str(), nullptr, 16);
	}

	/* Looks up a device by the rom string in argv[0]. Returns nullptr
	   when the argument is missing or no such device exists. */
	static IDev* arg_dev(JSContext* ctx, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);

		if (argc < 1 || self == nullptr || self->devices == nullptr)
			return nullptr;
		const char* rom = JS_ToCString(ctx, argv[0]);
		if (rom == nullptr)
			return nullptr;
		IDev* dev = self->devices->get_dev(rom_to_code(rom));
		JS_FreeCString(ctx, rom);

		return dev;
	}

	static JSValue js_log(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);

		if (argc < 1 || self == nullptr || self->logger == nullptr)
			return JS_UNDEFINED;
		const char* msg = JS_ToCString(ctx, argv[0]);
		if (msg == nullptr)
			return JS_EXCEPTION;
		self->logger->info(std::string("js: ") + msg);
		JS_FreeCString(ctx, msg);

		return JS_UNDEFINED;
	}

	/* ow.event("presence count=2"): an event line (Logger::event()),
	   "<kind> key=value ..." as the host writes them */
	static JSValue js_event(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);

		if (argc < 1 || self == nullptr || self->logger == nullptr)
			return JS_UNDEFINED;
		const char* msg = JS_ToCString(ctx, argv[0]);
		if (msg == nullptr)
			return JS_EXCEPTION;
		self->logger->event(msg);
		JS_FreeCString(ctx, msg);

		return JS_UNDEFINED;
	}

	static JSValue js_pio_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		int32_t pio = 0;

		if (argc < 2)
			return JS_FALSE;
		IDS2408* d = dynamic_cast<IDS2408*>(arg_dev(ctx, argc, argv));
		if (d == nullptr)
			return JS_FALSE;
		if (JS_ToInt32(ctx, &pio, argv[1]) < 0)
			return JS_EXCEPTION;

		return JS_NewBool(ctx, d->pio_set((uint8_t)pio) == 0xAA);
	}

	/* Reads argv[i] as a byte. Throws a JS RangeError, and returns
	   false, for anything outside 0..255. */
	static bool arg_u8(JSContext* ctx, JSValueConst v, const char* what, uint8_t& out)
	{
		int32_t n;

		if (JS_ToInt32(ctx, &n, v) < 0)
			return false;
		if (n < 0 || n > 255) {
			JS_ThrowRangeError(ctx, "%s must be 0..255, got %d", what, n);
			return false;
		}
		out = (uint8_t)n;
		return true;
	}

	/* pin numbers are 0..7, anything else would index past the
	   device's per-pin config */
	static bool arg_pin(JSContext* ctx, JSValueConst v, uint8_t& out)
	{
		int32_t n;

		if (JS_ToInt32(ctx, &n, v) < 0)
			return false;
		if (n < 0 || n > 7) {
			JS_ThrowRangeError(ctx, "pin must be 0..7, got %d", n);
			return false;
		}
		out = (uint8_t)n;
		return true;
	}

	static JSValue js_pin_switch(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		uint8_t pin, lvl = 0;
		int32_t state;

		if (argc < 3)
			return JS_FALSE;
		IDS2408* d = dynamic_cast<IDS2408*>(arg_dev(ctx, argc, argv));
		if (d == nullptr)
			return JS_FALSE;
		if (!arg_pin(ctx, argv[1], pin))
			return JS_EXCEPTION;
		if (JS_ToInt32(ctx, &state, argv[2]) < 0)
			return JS_EXCEPTION;
		if (state != OFF && state != ON && state != TOGGLE)
			return JS_ThrowRangeError(ctx, "state must be ow.ON, ow.OFF or ow.TOGGLE");
		if (argc > 3 && !arg_u8(ctx, argv[3], "level", lvl))
			return JS_EXCEPTION;

		return JS_NewBool(ctx, d->pin_switch(pin, (enum _pio_mode)state, lvl) == 0);
	}

	static JSValue js_level_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		uint8_t pin, lvl;

		if (argc < 3)
			return JS_FALSE;
		IDS2408* d = dynamic_cast<IDS2408*>(arg_dev(ctx, argc, argv));
		if (d == nullptr)
			return JS_FALSE;
		if (!arg_pin(ctx, argv[1], pin) || !arg_u8(ctx, argv[2], "level", lvl))
			return JS_EXCEPTION;

		return JS_NewBool(ctx, d->level_set(pin, lvl) == 0xAA);
	}

	static JSValue js_brightness_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		uint8_t val;

		if (argc < 2)
			return JS_FALSE;
		IDS2408* d = dynamic_cast<IDS2408*>(arg_dev(ctx, argc, argv));
		if (d == nullptr)
			return JS_FALSE;
		if (!arg_u8(ctx, argv[1], "brightness", val))
			return JS_EXCEPTION;

		return JS_NewBool(ctx, d->brightness_set(val) == 0);
	}

	static JSValue js_threshold_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		uint8_t val;

		if (argc < 2)
			return JS_FALSE;
		IDS2408* d = dynamic_cast<IDS2408*>(arg_dev(ctx, argc, argv));
		if (d == nullptr)
			return JS_FALSE;
		if (!arg_u8(ctx, argv[1], "threshold", val))
			return JS_EXCEPTION;

		return JS_NewBool(ctx, d->threshold_set(val) == 0);
	}

	static JSValue js_extport_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		uint8_t ddr, port;

		if (argc < 3)
			return JS_FALSE;
		IDS2408* d = dynamic_cast<IDS2408*>(arg_dev(ctx, argc, argv));
		if (d == nullptr)
			return JS_FALSE;
		if (!arg_u8(ctx, argv[1], "ddr", ddr) || !arg_u8(ctx, argv[2], "port", port))
			return JS_EXCEPTION;

		return JS_NewBool(ctx, d->extport_set(ddr, port) == 0);
	}

	/* Blocks the script (and the event it handles) for a short while,
	   the interrupt handler only sees it once the script runs on */
	static JSValue js_sleep(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		int32_t ms;

		if (argc < 1 || JS_ToInt32(ctx, &ms, argv[0]) < 0)
			return JS_EXCEPTION;
		if (ms < 0 || ms > SCRIPT_SLEEP_MAX_MS)
			return JS_ThrowRangeError(ctx, "ms must be 0..%d, got %d", SCRIPT_SLEEP_MAX_MS, ms);
		std::this_thread::sleep_for(std::chrono::milliseconds(ms));

		return JS_UNDEFINED;
	}

	static JSValue js_temp(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		IDS1820* d = dynamic_cast<IDS1820*>(arg_dev(ctx, argc, argv));

		if (d == nullptr)
			return JS_NULL;

		return JS_NewFloat64(ctx, d->temp_read(1));
	}

	static JSValue js_volt(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		int32_t ch = 0;

		if (argc < 2)
			return JS_NULL;
		IDS2450* d = dynamic_cast<IDS2450*>(arg_dev(ctx, argc, argv));
		if (d == nullptr)
			return JS_NULL;
		if (JS_ToInt32(ctx, &ch, argv[1]) < 0)
			return JS_EXCEPTION;

		return JS_NewFloat64(ctx, d->adc_get((uint8_t)ch));
	}

	/* Reads v as a role name, any case. Throws a JS RangeError, and
	   returns false, for an unknown one. */
	static bool arg_role(JSContext* ctx, JSValueConst v, PinRole& out)
	{
		const char* s = JS_ToCString(ctx, v);

		if (s == nullptr)
			return false;
		auto r = pin_role_parse(s);
		if (!r)
			JS_ThrowRangeError(ctx, "unknown role '%s'", s);
		JS_FreeCString(ctx, s);
		if (!r)
			return false;
		out = *r;
		return true;
	}

	static JSValue js_pins(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);
		PinRole role = PinRole::none;

		if (argc > 0 && !JS_IsUndefined(argv[0]) && !arg_role(ctx, argv[0], role))
			return JS_EXCEPTION;
		JSValue arr = JS_NewArray(ctx);
		if (self == nullptr || self->devices == nullptr)
			return arr;
		uint32_t i = 0;
		for (const auto& p : self->devices->pins(role)) {
			JSValue o = JS_NewObject(ctx);
			JS_SetPropertyStr(ctx, o, "rom", JS_NewString(ctx, p.rom.c_str()));
			JS_SetPropertyStr(ctx, o, "pin", JS_NewInt32(ctx, p.pin));
			JS_SetPropertyStr(ctx, o, "name", JS_NewString(ctx, p.name.c_str()));
			JS_SetPropertyStr(ctx, o, "role", JS_NewString(ctx, pin_role_str(p.role)));
			JS_SetPropertyStr(ctx, o, "room", JS_NewString(ctx, p.room.c_str()));
			JS_SetPropertyStr(ctx, o, "output", JS_NewBool(ctx, p.output));
			JS_SetPropertyStr(ctx, o, "on", JS_NewBool(ctx, p.on));
			JS_SetPropertyUint32(ctx, arr, i++, o);
		}

		return arr;
	}

	static JSValue js_temps(JSContext* ctx, JSValueConst, int, JSValueConst*)
	{
		JsEngine* self = engine_of(ctx);
		JSValue arr = JS_NewArray(ctx);

		if (self == nullptr || self->devices == nullptr)
			return arr;
		uint32_t i = 0;
		for (const auto& t : self->devices->temps()) {
			JSValue o = JS_NewObject(ctx);
			JS_SetPropertyStr(ctx, o, "rom", JS_NewString(ctx, t.rom.c_str()));
			JS_SetPropertyStr(ctx, o, "name", JS_NewString(ctx, t.name.c_str()));
			JS_SetPropertyStr(ctx, o, "room", JS_NewString(ctx, t.room.c_str()));
			JS_SetPropertyStr(ctx, o, "temp", t.ok ? JS_NewFloat64(ctx, t.temp) : JS_NULL);
			JS_SetPropertyStr(ctx, o, "hum", t.hum >= 0 ? JS_NewInt32(ctx, t.hum) : JS_NULL);
			JS_SetPropertyStr(ctx, o, "stale", JS_NewBool(ctx, t.stale));
			JS_SetPropertyStr(ctx, o, "window", JS_NewBool(ctx, t.window));
			JS_SetPropertyUint32(ctx, arr, i++, o);
		}
		return arr;
	}

	static JSValue js_role_switch(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);
		PinRole role;

		if (argc < 2 || self == nullptr || self->devices == nullptr)
			return JS_FALSE;
		if (!arg_role(ctx, argv[0], role))
			return JS_EXCEPTION;
		int on = JS_ToBool(ctx, argv[1]);
		if (on < 0)
			return JS_EXCEPTION;

		return JS_NewBool(ctx, self->devices->role_switch(role, on != 0) == 0);
	}

	// a room name, see room_parse(); "Kitchen" is "kitchen"
	static bool arg_room(JSContext* ctx, JSValueConst v, std::string& out)
	{
		const char* s = JS_ToCString(ctx, v);

		if (s == nullptr)
			return false;
		auto r = room_parse(s);
		if (!r || r->empty())
			JS_ThrowRangeError(ctx, "no room name '%s'", s);
		JS_FreeCString(ctx, s);
		if (!r || r->empty())
			return false;
		out = *r;
		return true;
	}

	static JSValue js_dark_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);
		std::string room;

		if (argc < 1 || self == nullptr || self->devices == nullptr)
			return JS_UNDEFINED;
		int dark = JS_ToBool(ctx, argv[0]);
		if (dark < 0)
			return JS_EXCEPTION;
		if (argc > 1 && !JS_IsUndefined(argv[1]) && !arg_room(ctx, argv[1], room))
			return JS_EXCEPTION;
		self->devices->dark_set(dark != 0, room);

		return JS_UNDEFINED;
	}

	static JSValue js_dark_clear(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);
		std::string room;

		if (argc < 1 || self == nullptr || self->devices == nullptr)
			return JS_UNDEFINED;
		if (!arg_room(ctx, argv[0], room))
			return JS_EXCEPTION;
		self->devices->dark_clear(room);

		return JS_UNDEFINED;
	}

	static JSValue js_is_dark(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);
		std::string room;

		if (self == nullptr || self->devices == nullptr)
			return JS_NULL;
		if (argc > 0 && !JS_IsUndefined(argv[0]) && !arg_room(ctx, argv[0], room))
			return JS_EXCEPTION;

		return JS_NewBool(ctx, self->devices->is_dark(room));
	}

	static JSValue js_file_add(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);
		int32_t size;

		if (argc < 2 || self == nullptr || self->files == nullptr)
			return JS_FALSE;
		if (JS_ToInt32(ctx, &size, argv[1]) < 0)
			return JS_EXCEPTION;
		const char* path = JS_ToCString(ctx, argv[0]);
		if (path == nullptr)
			return JS_EXCEPTION;
		/* the host knows the files by plugin, the scripts of this one
		   must not take each other's either */
		Script* sc = script_of(ctx);
		bool ok = self->script_owning(path) == nullptr || self->script_owning(path) == sc;
		ok = ok && self->files->file_add(self, path, size);
		if (ok)
			sc->files.insert(path);
		JS_FreeCString(ctx, path);

		return JS_NewBool(ctx, ok);
	}

	/* The one way a script writes a file of another plugin or script:
	   another script's onWrite() runs nested, the calling script's own
	   files give -EBUSY. */
	static int write_file(JsEngine* self, const std::string& path, const std::string& data)
	{
		bool was = self->nested_call;
		self->nested_call = true;
		int rc = self->files->file_write(path, data.data(), data.size());
		self->nested_call = was;
		return rc;
	}

	/* ow.notify()/ow.notify_photo(): file_write to a file of the
	   telegram plugin. False when it is not loaded or not set up. */
	static JSValue notify_file(JSContext* ctx, int argc, JSValueConst* argv, const char* file, bool second)
	{
		JsEngine* self = engine_of(ctx);
		size_t len, len2 = 0;

		if (argc < 1 || self == nullptr || self->files == nullptr)
			return JS_FALSE;
		const char* msg = JS_ToCStringLen(ctx, &len, argv[0]);
		if (msg == nullptr)
			return JS_EXCEPTION;
		std::string data(msg, len);
		JS_FreeCString(ctx, msg);
		/* photo: "url\ncaption" */
		if (second && argc > 1 && !JS_IsUndefined(argv[1])) {
			const char* cap = JS_ToCStringLen(ctx, &len2, argv[1]);
			if (cap == nullptr)
				return JS_EXCEPTION;
			data += "\n" + std::string(cap, len2);
			JS_FreeCString(ctx, cap);
		}
		return JS_NewBool(ctx, write_file(self, file, data) >= 0);
	}

	/* ow.file_read(path): a file of any plugin, null when it fails */
	static JSValue js_file_read(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);

		if (argc < 1 || self == nullptr || self->files == nullptr)
			return JS_NULL;
		const char* p = JS_ToCString(ctx, argv[0]);
		if (p == nullptr)
			return JS_EXCEPTION;
		std::string path(p);
		JS_FreeCString(ctx, p);
		std::vector<char> buf(16384);
		// another script's file runs its onRead() in here, nested;
		// one that is running itself (this one) gives -EBUSY
		bool was = self->nested_call;
		self->nested_call = true;
		int n = self->files->file_read(path, buf.data(), buf.size());
		self->nested_call = was;
		if (n < 0)
			return JS_NULL;
		return JS_NewStringLen(ctx, buf.data(), (size_t)n);
	}

	/* ow.file_write(path, data): data as text to a file of any plugin,
	   e.g. "alexa/announce"; true when it was taken */
	static JSValue js_file_write(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);
		size_t len;

		if (argc < 2 || self == nullptr || self->files == nullptr)
			return JS_FALSE;
		const char* p = JS_ToCString(ctx, argv[0]);
		if (p == nullptr)
			return JS_EXCEPTION;
		std::string path(p);
		JS_FreeCString(ctx, p);
		const char* d = JS_ToCStringLen(ctx, &len, argv[1]);
		if (d == nullptr)
			return JS_EXCEPTION;
		std::string data(d, len);
		JS_FreeCString(ctx, d);
		return JS_NewBool(ctx, write_file(self, path, data) >= 0);
	}

	static JSValue js_config_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		Script* sc = script_of(ctx);

		if (argc < 1 || sc == nullptr)
			return JS_FALSE;
		const char* k = JS_ToCString(ctx, argv[0]);
		if (k == nullptr)
			return JS_EXCEPTION;
		std::string key(k);
		JS_FreeCString(ctx, k);
		if (key.empty())
			return JS_FALSE;
		if (!sc->options.is_object())
			sc->options = json::object();
		if (argc < 2 || JS_IsUndefined(argv[1])) {
			sc->options.erase(key);
			return JS_TRUE;
		}
		JSValue str = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
		if (JS_IsException(str))
			return JS_EXCEPTION;
		const char* t = JS_ToCString(ctx, str);
		JS_FreeValue(ctx, str);
		if (t == nullptr)
			return JS_EXCEPTION;
		json v = json::parse(t, nullptr, false);
		JS_FreeCString(ctx, t);
		if (v.is_discarded())
			return JS_FALSE;
		sc->options[key] = std::move(v);
		return JS_TRUE;
	}

	/* ow.config(key[, default]): a setting of this script from the
	   config ("options" of its entry), any JSON value as a JS one; the
	   default, or undefined, when there is none. Without arguments all
	   of them as an object. Read at every call, so an edit of the file
	   below settings/plugins/jsengine/<script>/options is live. */
	static JSValue js_config(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		Script* sc = script_of(ctx);
		std::string text;

		if (sc == nullptr)
			return JS_UNDEFINED;
		if (argc < 1) {
			text = sc->options.dump();
		} else {
			const char* key = JS_ToCString(ctx, argv[0]);
			if (key == nullptr)
				return JS_EXCEPTION;
			auto it = sc->options.find(key);
			JS_FreeCString(ctx, key);
			if (it == sc->options.end())
				return argc > 1 ? JS_DupValue(ctx, argv[1]) : JS_UNDEFINED;
			text = it->dump();
		}
		return JS_ParseJSON(ctx, text.c_str(), text.size(), "<config>");
	}

	/* ow.notify(text): a message to the telegram plugin, by way of its
	   telegram/send file. */
	static JSValue js_notify(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		return notify_file(ctx, argc, argv, "telegram/send", false);
	}

	/* ow.notify_photo(url[, caption]): the telegram plugin fetches the
	   picture at url and sends it, see telegram/photo. */
	static JSValue js_notify_photo(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		return notify_file(ctx, argc, argv, "telegram/photo", true);
	}

	static JSValue js_file_remove(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);

		if (argc < 1 || self == nullptr || self->files == nullptr)
			return JS_FALSE;
		const char* path = JS_ToCString(ctx, argv[0]);
		if (path == nullptr)
			return JS_EXCEPTION;
		Script* sc = script_of(ctx);
		bool ok = sc->files.erase(path) > 0 && self->files->file_remove(self, path);
		JS_FreeCString(ctx, path);

		return JS_NewBool(ctx, ok);
	}

	static JSValue js_http_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);
		Script* sc = script_of(ctx);

		if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
			return JS_ThrowTypeError(ctx, "http_get(url, callback)");
		const char* u = JS_ToCString(ctx, argv[0]);
		if (u == nullptr)
			return JS_EXCEPTION;
		std::string url(u);
		JS_FreeCString(ctx, u);
		if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0)
			return JS_ThrowTypeError(ctx, "http_get: not an http(s) URL");
		if (self == nullptr || sc == nullptr || !self->curl_ready)
			return JS_FALSE;
		HttpReq req;
		req.url = std::move(url);
		return JS_NewBool(ctx, self->http_queue_add(*sc, std::move(req), argv[1]));
	}

	/* a string property of obj, false when it is there but no string */
	static bool str_prop(JSContext* ctx, JSValueConst obj, const char* name, std::string& out)
	{
		JSValue v = JS_GetPropertyStr(ctx, obj, name);
		bool ok = true;

		if (JS_IsString(v)) {
			const char* s = JS_ToCString(ctx, v);
			if (s) {
				out = s;
				JS_FreeCString(ctx, s);
			} else
				ok = false;
		} else if (!JS_IsUndefined(v) && !JS_IsNull(v))
			ok = false;
		JS_FreeValue(ctx, v);
		return ok;
	}

	static JSValue js_http_post(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);
		Script* sc = script_of(ctx);
		HttpReq req;

		if (argc < 4 || !JS_IsFunction(ctx, argv[3]))
			return JS_ThrowTypeError(ctx, "http_post(url, body, opts, callback)");
		for (int i = 0; i < 2; i++) {
			const char* s = JS_ToCString(ctx, argv[i]);
			if (s == nullptr)
				return JS_EXCEPTION;
			(i == 0 ? req.url : req.body) = s;
			JS_FreeCString(ctx, s);
		}
		if (req.url.rfind("http://", 0) != 0 && req.url.rfind("https://", 0) != 0)
			return JS_ThrowTypeError(ctx, "http_post: not an http(s) URL");
		JSValueConst opts = argv[2];
		if (JS_IsObject(opts)) {
			if (!str_prop(ctx, opts, "user", req.user) ||
			    !str_prop(ctx, opts, "password", req.password))
				return JS_ThrowTypeError(ctx, "http_post: user and password are strings");
			JSValue h = JS_GetPropertyStr(ctx, opts, "headers");
			// an array, or anything with a length (JS_IsArray() differs
			// between quickjs and quickjs-ng)
			if (JS_IsObject(h)) {
				JSValue len = JS_GetPropertyStr(ctx, h, "length");
				uint32_t n = 0;
				JS_ToUint32(ctx, &n, len);
				JS_FreeValue(ctx, len);
				for (uint32_t i = 0; i < n && i < 32; i++) {
					JSValue e = JS_GetPropertyUint32(ctx, h, i);
					const char* s = JS_ToCString(ctx, e);
					JS_FreeValue(ctx, e);
					if (s == nullptr) {
						JS_FreeValue(ctx, h);
						return JS_EXCEPTION;
					}
					// one header each, no smuggled lines
					if (std::strpbrk(s, "\r\n") == nullptr)
						req.headers.emplace_back(s);
					JS_FreeCString(ctx, s);
				}
			}
			JS_FreeValue(ctx, h);
		}
		if (self == nullptr || sc == nullptr || !self->curl_ready)
			return JS_FALSE;
		req.post = true;
		return JS_NewBool(ctx, self->http_queue_add(*sc, std::move(req), argv[3]));
	}

	bool http_queue_add(Script& sc, HttpReq req, JSValueConst cb)
	{
		size_t pending = 0;

		for (const auto& s : scripts)
			pending += s->http_cb.size();
		if (pending >= HTTP_MAX_PENDING)
			return false;
		uint64_t id = http_next++;
		sc.http_cb[id] = JS_DupValue(sc.ctx, cb);
		{
			std::lock_guard<std::mutex> lk(http_mtx);
			req.id = id;
			http_queue.push_back(std::move(req));
		}
		if (!http_thread.joinable()) {
			http_stop = false;
			http_thread = std::thread([this] { http_run(); });
		}
		http_cv.notify_one();
		return true;
	}

#ifdef JS_HTTP
	static size_t http_write(char* data, size_t size, size_t n, void* user)
	{
		std::string* body = (std::string*)user;

		if (body->size() + size * n > HTTP_MAX_BODY)
			return 0;   /* too large: fails the transfer */
		body->append(data, size * n);
		return size * n;
	}

	/* aborts a transfer when the plugin goes away */
	static int http_progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
	{
		return ((JsEngine*)user)->http_stop ? 1 : 0;
	}

	HttpRes http_fetch(const HttpReq& req)
	{
		HttpRes res{ req.id, 0, "", "" };
		CURL* c = curl_easy_init();

		if (c == nullptr) {
			res.body = "no curl handle";
			return res;
		}
		curl_easy_setopt(c, CURLOPT_URL, req.url.c_str());
		curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
		curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
		curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
		curl_easy_setopt(c, CURLOPT_MAXREDIRS, 3L);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)HTTP_TIMEOUT_S);
		curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
		curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(c, CURLOPT_USERAGENT, "in10dfs");
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, http_write);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, &res.body);
		curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, http_progress);
		curl_easy_setopt(c, CURLOPT_XFERINFODATA, this);
		curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
		curl_slist* hdrs = nullptr;
		if (req.post) {
			curl_easy_setopt(c, CURLOPT_POST, 1L);
			curl_easy_setopt(c, CURLOPT_POSTFIELDS, req.body.c_str());
			curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)req.body.size());
			// a POST is not followed elsewhere
			curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
			for (const auto& h : req.headers)
				hdrs = curl_slist_append(hdrs, h.c_str());
			if (hdrs)
				curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
		}
		if (!req.user.empty()) {
			curl_easy_setopt(c, CURLOPT_USERNAME, req.user.c_str());
			curl_easy_setopt(c, CURLOPT_PASSWORD, req.password.c_str());
			curl_easy_setopt(c, CURLOPT_HTTPAUTH, (long)(CURLAUTH_BASIC | CURLAUTH_DIGEST));
		}
		CURLcode rc = curl_easy_perform(c);
		curl_slist_free_all(hdrs);
		if (rc == CURLE_OK) {
			curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &res.status);
		} else {
			res.status = 0;
			res.body = curl_easy_strerror(rc);
		}
		curl_easy_cleanup(c);
		return res;
	}
#else
	HttpRes http_fetch(const HttpReq& req)
	{
		return { req.id, 0, "built without libcurl", "" };
	}
#endif

	static uint16_t icmp_sum(const void* data, size_t len)
	{
		const uint8_t* p = (const uint8_t*)data;
		uint32_t sum = 0;

		for (size_t i = 0; i + 1 < len; i += 2)
			sum += (uint32_t)(p[i] << 8 | p[i + 1]);
		if (len & 1)
			sum += (uint32_t)(p[len - 1] << 8);
		while (sum >> 16)
			sum = (sum & 0xffff) + (sum >> 16);
		return htons((uint16_t)~sum);
	}

	/* an echo reply to our request in buf? raw sockets get the IP
	   header too, and every ICMP packet of the host */
	static bool icmp_reply(const uint8_t* buf, ssize_t n, bool raw, uint16_t id, uint16_t seq)
	{
		if (raw) {
			if (n < (ssize_t)sizeof(iphdr))
				return false;
			size_t hl = (size_t)(((const iphdr*)buf)->ihl) * 4;
			if (n < (ssize_t)(hl + sizeof(icmphdr)))
				return false;
			buf += hl;
		} else if (n < (ssize_t)sizeof(icmphdr))
			return false;
		const icmphdr* h = (const icmphdr*)buf;
		// a datagram socket's id is the kernel's
		return h->type == ICMP_ECHOREPLY && ntohs(h->un.echo.sequence) == seq &&
			(!raw || ntohs(h->un.echo.id) == id);
	}

	HttpRes probe_run(const HttpReq& req)
	{
		HttpRes res{ req.id, 0, "", "" };
		sockaddr_in to{};

		to.sin_family = AF_INET;
		if (inet_pton(AF_INET, req.url.c_str(), &to.sin_addr) != 1)
			return res;
		// ICMP: unprivileged where ping_group_range allows, else raw (root)
		bool raw = false;
		int ic = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_ICMP);
		if (ic < 0) {
			ic = ::socket(AF_INET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_ICMP);
			raw = ic >= 0;
		}
		const uint16_t id = (uint16_t)(getpid() ^ (int)(req.id >> 16));
		const uint16_t seq = (uint16_t)req.id;
		if (ic >= 0) {
			icmphdr h{};
			h.type = ICMP_ECHO;
			h.un.echo.id = htons(id);
			h.un.echo.sequence = htons(seq);
			h.checksum = icmp_sum(&h, sizeof(h));
			if (::sendto(ic, &h, sizeof(h), 0, (sockaddr*)&to, sizeof(to)) < 0) {
				::close(ic);
				ic = -1;
			}
		}
		// TCP: an accept or a reset, both are from the host itself
		std::vector<int> tcp;
		for (int port : req.ports) {
			int t = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
			if (t < 0)
				continue;
			sockaddr_in a = to;
			a.sin_port = htons((uint16_t)port);
			if (::connect(t, (sockaddr*)&a, sizeof(a)) == 0 || errno == ECONNREFUSED) {
				res.status = 1;
				res.body = "tcp";
				::close(t);
				break;
			}
			if (errno == EINPROGRESS)
				tcp.push_back(t);
			else
				::close(t);
		}
		auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(PROBE_TIMEOUT_MS);
		while (res.status == 0 && !http_stop && (ic >= 0 || !tcp.empty())) {
			auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
				deadline - std::chrono::steady_clock::now()).count();
			if (left <= 0)
				break;
			std::vector<pollfd> fds;
			if (ic >= 0)
				fds.push_back({ ic, POLLIN, 0 });
			for (int t : tcp)
				fds.push_back({ t, POLLOUT, 0 });
			// short slices: a stop of the plugin is seen soon
			if (::poll(fds.data(), fds.size(), (int)std::min<long long>(left, 200)) < 0 && errno != EINTR)
				break;
			for (const auto& f : fds) {
				if (!f.revents)
					continue;
				if (f.fd == ic) {
					uint8_t buf[256];
					sockaddr_in from{};
					socklen_t fl = sizeof(from);
					ssize_t n;
					while ((n = ::recvfrom(ic, buf, sizeof(buf), 0, (sockaddr*)&from, &fl)) > 0) {
						if (from.sin_addr.s_addr == to.sin_addr.s_addr &&
						    icmp_reply(buf, n, raw, id, seq)) {
							res.status = 1;
							res.body = "icmp";
							break;
						}
						fl = sizeof(from);
					}
					continue;
				}
				int err = 0;
				socklen_t el = sizeof(err);
				if (getsockopt(f.fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 &&
				    (err == 0 || err == ECONNREFUSED)) {
					res.status = 1;
					res.body = "tcp";
				} else if (err != EINPROGRESS) {
					// unreachable, or no route: this port says nothing
					::close(f.fd);
					tcp.erase(std::find(tcp.begin(), tcp.end(), f.fd));
				}
			}
		}
		if (ic >= 0)
			::close(ic);
		for (int t : tcp)
			::close(t);
		return res;
	}

	static JSValue js_probe(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
	{
		JsEngine* self = engine_of(ctx);
		Script* sc = script_of(ctx);
		HttpReq req;

		if (argc < 3 || !JS_IsFunction(ctx, argv[2]))
			return JS_ThrowTypeError(ctx, "probe(ip, ports, callback)");
		const char* s = JS_ToCString(ctx, argv[0]);
		if (s == nullptr)
			return JS_EXCEPTION;
		req.url = s;
		JS_FreeCString(ctx, s);
		in_addr a;
		if (inet_pton(AF_INET, req.url.c_str(), &a) != 1)
			return JS_ThrowTypeError(ctx, "probe: not an IPv4 address");
		if (JS_IsObject(argv[1])) {
			JSValue len = JS_GetPropertyStr(ctx, argv[1], "length");
			uint32_t n = 0;
			JS_ToUint32(ctx, &n, len);
			JS_FreeValue(ctx, len);
			for (uint32_t i = 0; i < n && req.ports.size() < PROBE_MAX_PORTS; i++) {
				JSValue e = JS_GetPropertyUint32(ctx, argv[1], i);
				int32_t port = 0;
				int r = JS_ToInt32(ctx, &port, e);
				JS_FreeValue(ctx, e);
				if (r != 0)
					return JS_EXCEPTION;
				if (port < 1 || port > 65535)
					return JS_ThrowRangeError(ctx, "probe: port %d", port);
				req.ports.push_back(port);
			}
		} else
			req.ports.push_back(62078);
		if (self == nullptr || sc == nullptr)
			return JS_FALSE;
		req.probe = true;
		return JS_NewBool(ctx, self->http_queue_add(*sc, std::move(req), argv[2]));
	}

	void http_run()
	{
		for (;;) {
			HttpReq req;
			{
				std::unique_lock<std::mutex> lk(http_mtx);
				http_cv.wait(lk, [this] { return http_stop || !http_queue.empty(); });
				if (http_stop)
					return;
				req = std::move(http_queue.front());
				http_queue.pop_front();
			}
			HttpRes res = req.probe ? probe_run(req) : http_fetch(req);
			res.what = (req.probe ? "probe " : "") + req.url.substr(0, req.url.find('?'));
			std::lock_guard<std::mutex> lk(http_mtx);
			http_done.push_back(std::move(res));
		}
	}

	void http_shutdown()
	{
		{
			std::lock_guard<std::mutex> lk(http_mtx);
			http_stop = true;
			http_queue.clear();
		}
		http_cv.notify_all();
		if (http_thread.joinable())
			http_thread.join();
		http_done.clear();
	}

	/* hands the answers that came in to their scripts' callbacks; one of
	   a script reloaded since has nobody to go to */
	void http_deliver()
	{
		std::vector<HttpRes> done;
		{
			std::lock_guard<std::mutex> lk(http_mtx);
			done.swap(http_done);
		}
		for (auto& res : done) {
			for (auto& sc : scripts) {
				auto it = sc->http_cb.find(res.id);
				if (it == sc->http_cb.end())
					continue;
				JSContext* ctx = sc->ctx;
				JSValue cb = it->second;
				sc->http_cb.erase(it);
				JSValue argv[2] = { JS_NewInt32(ctx, (int32_t)res.status),
					JS_NewStringLen(ctx, res.body.data(), res.body.size()) };
				std::string what = "http callback of " + res.what;
				JSValue r = call_guarded(ctx, cb, JS_UNDEFINED, 2, argv, what.c_str(),
					HTTP_CB_TIMEOUT_MS);
				JS_FreeValue(ctx, r);
				JS_FreeValue(ctx, argv[0]);
				JS_FreeValue(ctx, argv[1]);
				JS_FreeValue(ctx, cb);
				break;
			}
		}
	}

	/* Runs periodically while script code executes; a non zero return
	   aborts it, which is what stops a runaway loop from hanging the
	   whole daemon. The first argument is the runtime in
	   older quickjs-ng, the context in newer (0.18): a template, so
	   JS_SetInterruptHandler() picks the one its JSInterruptHandler
	   takes. */
	template <typename RtOrCtx>
	static int js_interrupt(RtOrCtx*, void* opaque)
	{
		JsEngine* self = (JsEngine*)opaque;

		return std::chrono::steady_clock::now() > self->deadline ? 1 : 0;
	}

	void log_exception(JSContext* ctx, const char* what)
	{
		JSValue e = JS_GetException(ctx);
		const char* msg = JS_ToCString(ctx, e);

		// which script: with several, the message alone does not tell
		Script* sc = script_of(ctx);
		std::string name = sc ? std::filesystem::path(sc->path).filename().string() + ": " : "";
		if (logger)
			logger->error(std::format("jsengine: {}{} failed: {}", name, what, msg ? msg : "?"));
		if (msg)
			JS_FreeCString(ctx, msg);
		JS_FreeValue(ctx, e);
	}

	/* The runtime measures stack depth against the stack top of the
	   thread that last set it, but calls arrive from the background
	   poll worker and the FUSE threads alike. Every entry point calls
	   this first, before *any* QuickJS call - JS_ParseJSON() and
	   JS_Eval() check the stack too, not only running the script - or
	   a call from another thread fails with "Maximum call stack size
	   exceeded". Safe because the mutex means only one thread is ever
	   inside the engine. */
	void enter()
	{
		if (rt)
			JS_UpdateStackTop(rt);
	}

	/* Arms the watchdog, runs fn, and reports anything it threw. */
	JSValue call_guarded(JSContext* ctx, JSValue fn, JSValue self_obj, int argc, JSValue* argv,
		const char* what, int timeout_ms = SCRIPT_TIMEOUT_MS)
	{
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(timeout_ms);
		Script* sc = script_of(ctx);
		depth++;
		if (sc)
			sc->busy++;
		JSValue res = JS_Call(ctx, fn, self_obj, argc, argv);
		if (sc)
			sc->busy--;
		depth--;
		if (JS_IsException(res))
			log_exception(ctx, what);

		return res;
	}

	void register_globals(JSContext* ctx)
	{
		JSValue global = JS_GetGlobalObject(ctx);
		JSValue owobj = JS_NewObject(ctx);

		JS_SetPropertyStr(ctx, owobj, "log",
			JS_NewCFunction(ctx, js_log, "log", 1));
		JS_SetPropertyStr(ctx, owobj, "event",
			JS_NewCFunction(ctx, js_event, "event", 1));
		JS_SetPropertyStr(ctx, owobj, "pio_set",
			JS_NewCFunction(ctx, js_pio_set, "pio_set", 2));
		JS_SetPropertyStr(ctx, owobj, "pin_switch",
			JS_NewCFunction(ctx, js_pin_switch, "pin_switch", 4));
		JS_SetPropertyStr(ctx, owobj, "level_set",
			JS_NewCFunction(ctx, js_level_set, "level_set", 3));
		JS_SetPropertyStr(ctx, owobj, "brightness_set",
			JS_NewCFunction(ctx, js_brightness_set, "brightness_set", 2));
		JS_SetPropertyStr(ctx, owobj, "threshold_set",
			JS_NewCFunction(ctx, js_threshold_set, "threshold_set", 2));
		JS_SetPropertyStr(ctx, owobj, "extport_set",
			JS_NewCFunction(ctx, js_extport_set, "extport_set", 3));
		JS_SetPropertyStr(ctx, owobj, "sleep",
			JS_NewCFunction(ctx, js_sleep, "sleep", 1));
		/* states for pin_switch(), the values of enum _pio_mode */
		JS_SetPropertyStr(ctx, owobj, "OFF", JS_NewInt32(ctx, OFF));
		JS_SetPropertyStr(ctx, owobj, "ON", JS_NewInt32(ctx, ON));
		JS_SetPropertyStr(ctx, owobj, "TOGGLE", JS_NewInt32(ctx, TOGGLE));
		JS_SetPropertyStr(ctx, owobj, "temp",
			JS_NewCFunction(ctx, js_temp, "temp", 1));
		JS_SetPropertyStr(ctx, owobj, "volt",
			JS_NewCFunction(ctx, js_volt, "volt", 2));
		JS_SetPropertyStr(ctx, owobj, "pins",
			JS_NewCFunction(ctx, js_pins, "pins", 1));
		JS_SetPropertyStr(ctx, owobj, "temps",
			JS_NewCFunction(ctx, js_temps, "temps", 0));
		JS_SetPropertyStr(ctx, owobj, "role_switch",
			JS_NewCFunction(ctx, js_role_switch, "role_switch", 2));
		JS_SetPropertyStr(ctx, owobj, "dark_set",
			JS_NewCFunction(ctx, js_dark_set, "dark_set", 1));
		JS_SetPropertyStr(ctx, owobj, "dark_clear",
			JS_NewCFunction(ctx, js_dark_clear, "dark_clear", 1));
		JS_SetPropertyStr(ctx, owobj, "is_dark",
			JS_NewCFunction(ctx, js_is_dark, "is_dark", 1));
		JS_SetPropertyStr(ctx, owobj, "file_add",
			JS_NewCFunction(ctx, js_file_add, "file_add", 2));
		JS_SetPropertyStr(ctx, owobj, "file_remove",
			JS_NewCFunction(ctx, js_file_remove, "file_remove", 1));
		JS_SetPropertyStr(ctx, owobj, "config",
			JS_NewCFunction(ctx, js_config, "config", 2));
		JS_SetPropertyStr(ctx, owobj, "notify",
			JS_NewCFunction(ctx, js_notify, "notify", 1));
		JS_SetPropertyStr(ctx, owobj, "notify_photo",
			JS_NewCFunction(ctx, js_notify_photo, "notify_photo", 2));
		JS_SetPropertyStr(ctx, owobj, "http_get",
			JS_NewCFunction(ctx, js_http_get, "http_get", 2));
		JS_SetPropertyStr(ctx, owobj, "http_post",
			JS_NewCFunction(ctx, js_http_post, "http_post", 4));
		JS_SetPropertyStr(ctx, owobj, "file_read",
			JS_NewCFunction(ctx, js_file_read, "file_read", 1));
		JS_SetPropertyStr(ctx, owobj, "file_write",
			JS_NewCFunction(ctx, js_file_write, "file_write", 2));
		JS_SetPropertyStr(ctx, owobj, "config_set",
			JS_NewCFunction(ctx, js_config_set, "config_set", 2));
		JS_SetPropertyStr(ctx, owobj, "probe",
			JS_NewCFunction(ctx, js_probe, "probe", 3));
		JS_SetPropertyStr(ctx, global, "ow", owobj);
		JS_FreeValue(ctx, global);
	}

	/* the script that added path, nullptr if none did */
	Script* script_owning(const std::string& path)
	{
		for (auto& sc : scripts)
			if (sc->files.count(path))
				return sc.get();
		return nullptr;
	}

	/* the files of a script that goes away with its context */
	void drop_files(Script& sc)
	{
		if (files)
			for (const auto& f : sc.files)
				files->file_remove(this, f);
		sc.files.clear();
	}

	void free_context(Script& sc)
	{
		drop_files(sc);
		if (sc.ctx) {
			for (auto& [id, cb] : sc.http_cb)
				JS_FreeValue(sc.ctx, cb);
			sc.http_cb.clear();
			JS_FreeContext(sc.ctx);
			sc.ctx = nullptr;
		}
	}

	/* Throws away the script's context and builds a fresh one, so a
	   reloaded script starts from a clean global object instead of
	   inheriting whatever the previous version defined. The runtime is
	   shared and kept. */
	bool reset_context(Script& sc)
	{
		free_context(sc);
		sc.ctx = JS_NewContext(rt);
		if (sc.ctx == nullptr) {
			if (logger)
				logger->error(std::format("jsengine: cannot create context for {}", sc.path));
			return false;
		}
		JS_SetContextOpaque(sc.ctx, &sc);
		register_globals(sc.ctx);

		return true;
	}

	void load_script(Script& sc)
	{
		std::ifstream f(sc.path);

		if (!f) {
			if (logger)
				logger->error(std::format("jsengine: cannot open script {}", sc.path));
			return;
		}
		std::stringstream buf;
		buf << f.rdbuf();
		std::string src = buf.str();

		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(SCRIPT_TIMEOUT_MS);
		JSValue res = JS_Eval(sc.ctx, src.c_str(), src.size(), sc.path.c_str(),
			JS_EVAL_TYPE_GLOBAL);
		if (JS_IsException(res))
			log_exception(sc.ctx, sc.path.c_str());
		else if (logger)
			logger->info(std::format("jsengine: loaded {}", sc.path));
		JS_FreeValue(sc.ctx, res);
		sc.schema = script_schema(sc);
	}

	/* the script's OPTIONS, a global of it (var, let or const), as JSON */
	json script_schema(Script& sc)
	{
		static const char probe[] =
			"typeof OPTIONS == 'object' && OPTIONS !== null ? JSON.stringify(OPTIONS) : ''";
		deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(SCRIPT_TIMEOUT_MS);
		JSValue v = JS_Eval(sc.ctx, probe, sizeof(probe) - 1, "<options>", JS_EVAL_TYPE_GLOBAL);
		json out;
		if (JS_IsString(v)) {
			const char* t = JS_ToCString(sc.ctx, v);
			if (t) {
				json j = json::parse(t, nullptr, false);
				if (j.is_object())
					out = std::move(j);
				JS_FreeCString(sc.ctx, t);
			}
		} else if (JS_IsException(v)) {
			JS_FreeValue(sc.ctx, JS_GetException(sc.ctx));
		}
		JS_FreeValue(sc.ctx, v);
		return out;
	}

	/* A script reloaded after the start missed ACT_INITIALIZED and
	   ACT_READY, which is where a script typically sets itself up (adds
	   its files, ...). They are handed to it again, to it alone. */
	void replay(Script& sc)
	{
		for (int code : seen)
			script_action(sc, ActionEvent{ code, 0, nullptr });
	}

	/* (Re)loads a script from its file as it is now */
	void start_script(Script& sc)
	{
		std::error_code ec;

		sc.hash = file_hash(sc.path);
		sc.mtime = std::filesystem::last_write_time(sc.path, ec);
		if (reset_context(sc))
			load_script(sc);
	}

	/* Reloads the script if the file changed on disk since it was last
	   loaded. A missing file (an editor in the middle of replacing it)
	   is left for the next event to look at. */
	void check_script(Script& sc)
	{
		std::error_code ec;

		auto mtime = std::filesystem::last_write_time(sc.path, ec);
		if (ec || mtime == sc.mtime)
			return;
		sc.mtime = mtime;
		/* touched or saved unchanged: keep the running script's state */
		uint64_t hash = file_hash(sc.path);
		if (hash == 0 || hash == sc.hash)
			return;
		sc.hash = hash;
		if (logger)
			logger->info(std::format("jsengine: {} changed, reloading", sc.path));
		if (reset_context(sc)) {
			load_script(sc);
			replay(sc);
		}
	}

	/* Calls the script function name(path[, data]) for a file of a
	   script. Sets res, the caller frees it in ctx; an errno when there
	   is nothing to call or it threw. */
	int call_file(const char* name, const string& path, const char* data, size_t size,
		JSValue& res, JSContext*& ctx)
	{
		/* from inside a script only an onRead()/onWrite() of another
		   one, by ow.file_read()/ow.file_write() */
		bool nested = depth > 0;
		if (nested && !nested_call)
			return -EBUSY;
		enter();
		Script* sc = script_owning(path);
		if (sc == nullptr)
			return -ENOENT;
		if (sc->busy)
			return -EBUSY;
		/* an edited script is loaded before, like for an action; that
		   may well have dropped this file. Not nested: a reload runs
		   events, the outer script is in the middle of one */
		if (!nested)
			check_script(*sc);
		if (sc->ctx == nullptr || sc->files.count(path) == 0)
			return -ENOENT;
		ctx = sc->ctx;
		JSValue global = JS_GetGlobalObject(ctx);
		JSValue fn = JS_GetPropertyStr(ctx, global, name);
		int err = 0;

		if (JS_IsFunction(ctx, fn)) {
			JSValue argv[2];
			argv[0] = JS_NewString(ctx, path.c_str());
			argv[1] = data ? JS_NewStringLen(ctx, data, size) : JS_UNDEFINED;
			res = call_guarded(ctx, fn, global, data ? 2 : 1, argv, name);
			if (JS_IsException(res)) {
				JS_FreeValue(ctx, res);
				err = -EIO;
			}
			JS_FreeValue(ctx, argv[0]);
			JS_FreeValue(ctx, argv[1]);
		} else {
			err = -EACCES;
		}
		JS_FreeValue(ctx, fn);
		JS_FreeValue(ctx, global);

		return err;
	}

	/* onAction() of one script, 0 when it has none or it threw */
	int32_t script_action(Script& sc, const ActionEvent& ev)
	{
		int32_t ret = 0;

		check_script(sc);
		if (sc.ctx == nullptr)
			return 0;
		JSContext* ctx = sc.ctx;
		JSValue global = JS_GetGlobalObject(ctx);
		JSValue fn = JS_GetPropertyStr(ctx, global, "onAction");

		if (JS_IsFunction(ctx, fn)) {
			std::string payload = ev.data ? ev.data->dump() : std::string();
			JSValue argv[3];

			argv[0] = JS_NewInt32(ctx, ev.code);
			argv[1] = JS_NewInt32(ctx, ev.val);
			argv[2] = ev.data
				? JS_ParseJSON(ctx, payload.c_str(), payload.size(), "<event>")
				: JS_NULL;
			if (JS_IsException(argv[2])) {
				/* report it here rather than hand the script an
				   exception object as its payload */
				log_exception(ctx, "event payload");
				argv[2] = JS_NULL;
			}

			JSValue res = call_guarded(ctx, fn, global, 3, argv, "onAction");
			if (!JS_IsException(res))
				JS_ToInt32(ctx, &ret, res);
			JS_FreeValue(ctx, res);
			for (int i = 0; i < 3; i++)
				JS_FreeValue(ctx, argv[i]);
		}
		JS_FreeValue(ctx, fn);
		JS_FreeValue(ctx, global);

		return ret;
	}

public:
	JsEngine() : logger(nullptr), devices(nullptr), rt(nullptr), depth(0) {}

	void info() override {
		std::cout << "QuickJS engine " << JS_GetVersion() << std::endl;
	}

	/* only the runtime, the scripts come with the config */
	void init(ILogger* logger, IDevices* devices) override
	{
		this->logger = logger;
		this->devices = devices;

		rt = JS_NewRuntime();
		if (rt == nullptr) {
			logger->error("jsengine: cannot create runtime");
			return;
		}
		JS_SetInterruptHandler(rt, js_interrupt, this);
#ifdef JS_HTTP
		curl_ready = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
#endif
		logger->debug("jsengine: initialized");
	}

	void exit() override
	{
		/* no answer can come in any more once the contexts go */
		http_shutdown();
#ifdef JS_HTTP
		if (curl_ready)
			curl_global_cleanup();
		curl_ready = false;
#endif
		std::lock_guard<std::recursive_mutex> lock(mtx);

		/* freeing runs the garbage collector, also stack checked */
		enter();
		for (auto& sc : scripts)
			free_context(*sc);
		scripts.clear();
		if (rt) {
			JS_FreeRuntime(rt);
			rt = nullptr;
		}
		logger = nullptr;
		devices = nullptr;
	}

	/* A script with settings is {"path", "options"}, one without just
	   its path. "script" for a single one, as configs before there
	   were several */
	json config_get() const override
	{
		json j;
		auto entry = [](const Script& sc) {
			if (sc.options.empty())
				return json(sc.path);
			return json{ { "path", sc.path }, { "options", sc.options } };
		};

		if (scripts.size() == 1 && scripts[0]->options.empty()) {
			j["script"] = scripts[0]->path;
		} else {
			j["scripts"] = json::array();
			for (const auto& sc : scripts)
				j["scripts"].push_back(entry(*sc));
		}
		return j;
	}

	/* The name a script has below settings/plugins/jsengine/: its file
	   name without the extension. A second one of the same name gets
	   "_2", "_3", ... */
	std::string script_name(size_t idx) const
	{
		std::string base = std::filesystem::path(scripts[idx]->path).stem().string();
		/* "add" is the file to add a script with, see option_set() */
		int n = base == ADD_FILE ? 2 : 1;

		for (size_t i = 0; i < idx; i++)
			if (std::filesystem::path(scripts[i]->path).stem().string() == base)
				n++;
		return n == 1 ? base : base + "_" + std::to_string(n);
	}

	/* {"door_bell": {"path": ..., "options": {...}}, ...} */
	json options_get() const override
	{
		json j = json::object();

		for (size_t i = 0; i < scripts.size(); i++)
			j[script_name(i)] = json{ { "path", scripts[i]->path },
				{ "options", scripts[i]->options } };
		j[ADD_FILE] = "";
		return j;
	}

	/* {"heating": {"options": <its OPTIONS>}, ...} */
	json options_schema() const override
	{
		json j = json::object();

		for (size_t i = 0; i < scripts.size(); i++)
			if (scripts[i]->schema.is_object())
				j[script_name(i)] = json{ { "options", scripts[i]->schema } };
		return j;
	}

	/* [script, "options", key, ...]: takes effect at once, ow.config()
	   reads it from here. The path is the file the config names. */
	int option_set(const std::vector<std::string>& path, const json& value, bool create) override
	{
		std::lock_guard<std::recursive_mutex> lock(mtx);
		Script* sc = nullptr;

		if (path.size() == 1 && path[0] == ADD_FILE) {
			/* "touch add" or the open before the write: the path
			   comes with the write */
			if (create || (value.is_string() && value.get<std::string>().empty()))
				return 0;
			if (!value.is_string())
				return -EINVAL;
			return add_script(value.get<std::string>());
		}
		if (path.size() < 2)
			return -EISDIR;
		for (size_t i = 0; i < scripts.size(); i++)
			if (script_name(i) == path[0])
				sc = scripts[i].get();
		if (sc == nullptr)
			return -ENOENT;
		if (path[1] == "path")
			return path.size() == 2 ? -EPERM : -ENOENT;
		if (path[1] != "options")
			return -ENOENT;
		if (path.size() == 2)
			return -EISDIR;
		json* node = &sc->options;
		for (size_t i = 2; i < path.size(); i++) {
			if (!node->is_object())
				return -ENOENT;
			if (!node->contains(path[i])) {
				// not set yet: one of its OPTIONS, or a new one made
				if (!create && schema_at(sc->schema,
						std::vector<std::string>(path.begin() + 2, path.end())) == nullptr)
					return -ENOENT;
				(*node)[path[i]] = i + 1 == path.size() ? json(nullptr) : json::object();
			}
			node = &(*node)[path[i]];
		}
		if (node->is_object() && schema_at(sc->schema,
				std::vector<std::string>(path.begin() + 2, path.end())) == nullptr)
			return -EISDIR;
		*node = value;
		return 0;
	}

	/* rmdir settings/plugins/jsengine/<script>: stops it and takes it
	   out of the config */
	int option_remove(const std::vector<std::string>& path) override
	{
		std::lock_guard<std::recursive_mutex> lock(mtx);

		if (path.size() != 1)
			return -EPERM;
		for (size_t i = 0; i < scripts.size(); i++) {
			if (script_name(i) != path[0])
				continue;
			enter();
			if (logger)
				logger->info(std::format("jsengine: stopping {}", scripts[i]->path));
			free_context(*scripts[i]);
			scripts.erase(scripts.begin() + (long)i);
			return 0;
		}
		return -ENOENT;
	}

	/* a script more, at the end of the list, started at once */
	int add_script(const std::string& path)
	{
		std::error_code ec;

		if (rt == nullptr)
			return -EIO;
		if (path.empty() || path[0] != '/' || !std::filesystem::is_regular_file(path, ec))
			return -ENOENT;
		for (const auto& sc : scripts)
			if (sc->path == path)
				return -EEXIST;
		enter();
		scripts.push_back(std::make_unique<Script>());
		Script& sc = *scripts.back();
		sc.engine = this;
		sc.path = path;
		if (logger)
			logger->info(std::format("jsengine: adding {}", path));
		start_script(sc);
		replay(sc);
		return 0;
	}

	/* "scripts": a list of files, or "script": one. Also the reload
	   path: Plugins::reload() hands an unchanged plugin its own config
	   back so it can re-read external files. A script that stays in the
	   list keeps running, with its state, unless its file changed; one
	   that is no longer in it is stopped. */
	void config_set(const json& j) override
	{
		std::lock_guard<std::recursive_mutex> lock(mtx);
		std::vector<std::string> want;
		/* by path; a script given as a plain path has none */
		std::map<std::string, json> opts;

		if (rt == nullptr)
			return;
		if (j.contains("scripts")) {
			for (const auto& p : j.at("scripts")) {
				if (p.is_string() && !p.get<std::string>().empty()) {
					want.push_back(p.get<std::string>());
				} else if (p.is_object() && !p.value("path", "").empty()) {
					want.push_back(p.value("path", ""));
					if (p.contains("options") && p["options"].is_object())
						opts[want.back()] = p["options"];
				}
			}
		} else if (!j.value("script", "").empty()) {
			want.push_back(j.value("script", ""));
		} else {
			return;
		}
		enter();
		/* the new list in place before any script starts, so a script
		   adding a file sees those of every other one */
		std::vector<std::unique_ptr<Script>> next;
		std::vector<Script*> start;
		for (const auto& path : want) {
			if (std::any_of(next.begin(), next.end(),
					[&](const auto& sc) { return sc->path == path; }))
				continue;
			auto it = std::find_if(scripts.begin(), scripts.end(),
				[&](const auto& sc) { return sc && sc->path == path; });
			if (it != scripts.end()) {
				next.push_back(std::move(*it));
				/* same contents: leave it and its state alone rather
				   than re-evaluating it for nothing */
				if (next.back()->ctx == nullptr || file_hash(path) != next.back()->hash)
					start.push_back(next.back().get());
				continue;
			}
			next.push_back(std::make_unique<Script>());
			next.back()->engine = this;
			next.back()->path = path;
			start.push_back(next.back().get());
		}
		/* what is left was taken out of the list */
		for (auto& sc : scripts)
			if (sc) {
				if (logger)
					logger->info(std::format("jsengine: stopping {}", sc->path));
				free_context(*sc);
			}
		/* the settings first: a script reads them as it starts */
		for (auto& sc : next) {
			auto it = opts.find(sc->path);
			sc->options = it != opts.end() ? it->second : json::object();
		}
		scripts = std::move(next);
		for (Script* sc : start) {
			start_script(*sc);
			replay(*sc);
		}
	}

	/* every script in turn, the results added up like the host does
	   for the plugins */
	int action(const ActionEvent& ev) override
	{
		std::lock_guard<std::recursive_mutex> lock(mtx);
		int ret = 0;

		if (depth > 0) {
			/* reached from inside a script callback, e.g. the script
			   drove a PIO and ds2408::pio_set() dispatched
			   ACT_DEV_CHANGE straight back at us: QuickJS cannot run
			   another handler now, it gets it when this one is done */
			if (deferred.size() < MAX_DEFERRED)
				deferred.push_back({ ev.code, ev.val,
					ev.data ? std::optional<json>(*ev.data) : std::nullopt });
			else if (logger)
				logger->warn(std::format("jsengine: too many events meanwhile, dropping action {}", ev.code));
			return 0;
		}
		enter();
		http_deliver();
		for (auto& sc : scripts)
			ret += script_action(*sc, ev);
		// after sending it, or a script reloaded during it got it twice
		if ((ev.code == ACT_INITIALIZED || ev.code == ACT_READY) &&
				std::find(seen.begin(), seen.end(), ev.code) == seen.end())
			seen.push_back(ev.code);
		deliver_deferred();

		return ret;
	}

	/* the actions that came in while a script ran, once none runs; one
	   may bring more (a script switching on every change), so only so
	   many rounds */
	void deliver_deferred()
	{
		if (depth > 0)
			return;
		for (int n = 0; !deferred.empty(); n++) {
			if (n >= MAX_DEFERRED) {
				if (logger)
					logger->warn(std::format("jsengine: scripts keep switching on their own changes, "
						"dropping {} events", deferred.size()));
				deferred.clear();
				break;
			}
			Deferred d = std::move(deferred.front());
			deferred.pop_front();
			ActionEvent e{ d.code, d.val, d.data ? &*d.data : nullptr };
			for (auto& sc : scripts)
				script_action(*sc, e);
		}
	}

	int fs_read(const string& path, char* buf, size_t size) override
	{
		std::lock_guard<std::recursive_mutex> lock(mtx);
		// what came in meanwhile goes out once all here is done
		struct Later { JsEngine* e; ~Later() { e->deliver_deferred(); } } later{ this };
		JSValue res;
		JSContext* ctx = nullptr;
		int err = call_file("onRead", path, nullptr, 0, res, ctx);

		if (err)
			return err;
		if (JS_IsNull(res) || JS_IsUndefined(res)) {
			JS_FreeValue(ctx, res);
			return -EACCES;
		}
		/* anything else as text, a number reads as "42" */
		size_t len;
		const char* str = JS_ToCStringLen(ctx, &len, res);
		JS_FreeValue(ctx, res);
		if (str == nullptr) {
			log_exception(ctx, "onRead result");
			return -EIO;
		}
		len = std::min(len, size);
		std::memcpy(buf, str, len);
		JS_FreeCString(ctx, str);

		return (int)len;
	}

	int fs_write(const string& path, const char* buf, size_t size) override
	{
		std::lock_guard<std::recursive_mutex> lock(mtx);
		// what came in meanwhile goes out once all here is done
		struct Later { JsEngine* e; ~Later() { e->deliver_deferred(); } } later{ this };
		JSValue res;
		JSContext* ctx = nullptr;
		int err = call_file("onWrite", path, buf, size, res, ctx);

		if (err)
			return err;
		bool refused = JS_IsBool(res) && !JS_ToBool(ctx, res);
		JS_FreeValue(ctx, res);

		return refused ? -EINVAL : (int)size;
	}
};

// These functions are the "doorway" into the library
extern "C" Plugin* create_plugin() {
	return new JsEngine();
}

extern "C" void destroy_plugin(Plugin* p) {
	delete p;
}
