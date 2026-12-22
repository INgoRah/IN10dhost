#include <fstream>
#include <iostream>
#include <string>
// swtable parsing
#include <charconv>
#include <string_view>
#include <vector>
#include "nlohmann/json.hpp"

#include "main.h"
#include "fs.h"
#include "switch_handler.h"
#include "ow_devices.h"
#include "ds2408.h"
#include "ds1820.h"
#include "plugins.h"
#include "parse.h"

extern Plugins plugins;

static int latch_code(union s_adr src);

struct _sw_tbl sw_tbl[MAX_SWITCHES];

// out-of-line definition of the private static members declared in
// switch_handler.h; this counts as class scope for access control, so
// it can take the address of the private handlers below directly.
// "add"/"del"/"disable"/"enable" are write-only (no read handler); fs_table::open() still
// opens them, since they otherwise could never be written to at all.
const FsEntry<SwitchHandler> SwitchHandler::table[] = {
	{ "add", 32, 0, false, nullptr, nullptr, nullptr, &SwitchHandler::w_add },
	{ "del", 32, 0, false, nullptr, nullptr, nullptr, &SwitchHandler::w_del },
	{ "dark", 2, 0, false, nullptr, nullptr, &SwitchHandler::r_dark, &SwitchHandler::w_dark },
	{ "disable", 32, 0, false, nullptr, nullptr, nullptr, &SwitchHandler::w_disable },
	{ "enable", 32, 0, false, nullptr, nullptr, nullptr, &SwitchHandler::w_enable },
	{ "list", 0, 0, false, nullptr, &SwitchHandler::list_size, &SwitchHandler::r_list, nullptr },
};
const size_t SwitchHandler::n_table = sizeof(SwitchHandler::table) / sizeof(SwitchHandler::table[0]);

void to_json(json& j, const _sw_tbl& b) {
	j = json{
		{"src_bus", b.src.sa.bus },
		{"src_adr", b.src.sa.adr },
		{"src_latch", b.src.sa.latch },
		{"src_press", b.src.sa.press },
		{"dst_bus", b.dst.da.bus},
		{"dst_adr", b.dst.da.adr},
		{"dst_pio", b.dst.da.pio},
		{"dst_type", b.dst.da.type},
		{"secs", b.secs},
		{"on_press", b.on_press},
		{"cond", b.cond},
		{"disabled", b.disabled}
	};
}

void from_json(const json& j, _sw_tbl& b) {
	int d;

	if (j.contains("src_adr")) {
		j.at("src_bus").get_to<int>(d);
		b.src.sa.bus = d;
		j.at("src_adr").get_to(d);
		b.src.sa.adr = d;
		j.at("src_latch").get_to(d);
		b.src.sa.latch = d;
		j.at("src_press").get_to(d);
		b.src.sa.press = d;
		j.at("dst_bus").get_to(d);
		b.dst.da.bus = d;
		j.at("dst_adr").get_to(d);
		b.dst.da.adr = d;
		j.at("dst_pio").get_to(d);
		b.dst.da.pio = d;
	}
	if (j.contains("dst_type")) {
		j.at("dst_type").get_to(d);
		b.dst.da.type = d;
	}
	// older configs have no timed switches
	if (j.contains("secs"))
		j.at("secs").get_to(b.secs);
	if (j.contains("on_press"))
		j.at("on_press").get_to(b.on_press);
	if (j.contains("cond"))
		j.at("cond").get_to(b.cond);
	if (j.contains("disabled"))
		j.at("disabled").get_to(b.disabled);
}

bool parse_buf(std::string_view buf, struct _sw_tbl& sw)
{
	int vals[6];
	const char* ptr = buf.data();
	const char* end = buf.data() + buf.size();

	// zero first: src.sa.res and dst.da.type are never assigned below,
	// so without this sw.src.data/sw.dst.data (used for equality
	// elsewhere, e.g. deleting a switch) would compare whatever
	// garbage those bits held on the caller's stack instead of being
	// deterministic
	sw = {};
	if (buf.size() < (5 + 5)) {
		logger.warn (std::format("size mismatch {}", buf));
		return false;
	}
	// expecting any of
	// [bus] [adr] [latch] [bus] [adr] [pio]
	// [bus].[adr].[latch] [bus].[adr].[pio]
	// [bus].[adr].[latch] -> [bus].[adr].[pio]
	// '.', '-' and '>' are just delimiters here, same as whitespace -
	// from_chars already stops an int at the first one of these on its
	// own (a leading '-' it would otherwise read as a sign never makes
	// sense for these always-non-negative fields), so accepting all of
	// the above only takes skipping them between numbers as well.
	// Anything left over past the 6th number (including a stray
	// trailing "->") is simply never looked at below.
	for (int i = 0; i < 6; ++i) {
		// Skip leading whitespace/delimiter characters manually if needed
		while (ptr < end && (std::isspace(*ptr) || *ptr == '.' || *ptr == '-' || *ptr == '>')) ptr++;

		auto [next, ec] = std::from_chars(ptr, end, vals[i]);
		if (ec != std::errc{}) {
			logger.warn (std::format("parse error {}", buf));
			return false; // Parse error
		}
		ptr = next;
	}

	// Assign to your variables
	sw.src.sa.bus = (uint8_t)(vals[0] & 0xff);
	sw.src.sa.adr = (uint8_t)(vals[1] & 0xff);
	uint8_t latch = (uint8_t)(vals[2] & 0xff);
	if (latch - 20 > 0) {
		/* pressing */
		sw.src.sa.press = 2;
		sw.src.sa.latch = latch - 20;
	} else if (latch - 10 > 0) {
		/* press long */
		sw.src.sa.press = 1;
		sw.src.sa.latch = latch - 10;
	} else {
		sw.src.sa.latch = latch;
		sw.src.sa.press = 0;
	}
	sw.dst.da.bus = (uint8_t)(vals[3] & 0xff);
	sw.dst.da.adr = (uint8_t)(vals[4] & 0xff);
	sw.dst.da.pio = (uint8_t)(vals[5] & 0xff);

	// optional, a timed switch: [secs] [on_press]
	// on_press: 0 a press restarts the timer, 1 it switches off
	// Only taken when it is a number, so other trailing text is still
	// ignored as before.
	int opt[2] = { 0, SW_ON_PRESS_RETRIGGER };
	for (int i = 0; i < 2; ++i) {
		while (ptr < end && std::isspace(*ptr)) ptr++;
		if (ptr == end || !std::isdigit(*ptr))
			break;
		auto [next, ec] = std::from_chars(ptr, end, opt[i]);
		if (ec != std::errc{})
			break;
		ptr = next;
	}
	if (opt[0] > 0xffff || opt[1] > SW_ON_PRESS_OFF) {
		logger.warn (std::format("timed switch out of range {}", buf));
		return false;
	}
	sw.secs = (uint16_t)opt[0];
	sw.on_press = (uint8_t)opt[1];
	// optional, last: "dark", switches on only while it is dark
	while (ptr < end && std::isspace(*ptr)) ptr++;
	if (std::string_view(ptr, end - ptr).starts_with("dark"))
		sw.cond = SW_COND_DARK;
	if (is_all_off(sw.dst) && (sw.secs || sw.cond != SW_COND_NONE)) {
		logger.warn(std::format("all lights off takes no timing or condition, ignored: {}", buf));
		sw.secs = 0;
		sw.on_press = SW_ON_PRESS_RETRIGGER;
		sw.cond = SW_COND_NONE;
	}

	return true;
}

SwitchHandler::SwitchHandler()
{
	cur_latch = 0;
	this->ds = nullptr;
	mode = MODE_ALRAM_HANDLING | MODE_ALRAM_POLLING | MODE_AUTO_SWITCH;
}

SwitchHandler::SwitchHandler(OwDevices* devs)  : SwitchHandler()
{
	this->ow = devs;
}

uint8_t SwitchHandler::bitnumber()
{
	int i, res = 1;

	for (i = 0x1; i <= 0x80; i = i << 1) {
		if (cur_latch & i) {
			cur_latch -= i;
			return res;
		}
		res++;
	}
	/* invalid */
	return 0xff;
}

void SwitchHandler::begin(DS2482 *ds)
{
	this->ds = ds;
	logger.info("starting switch handler");
}

/* Convert from alarm location to a lookup table format (16 bit)
 * latch - bit mask to be converted to bit number
 * press - 0: pressing, > 0: press time
 *
 * latch = cur_latch (from data[2])
 * press = data[6]
 */
uint16_t SwitchHandler::srcData(uint8_t busNr, uint8_t adr1)
{
	union s_adr src;
	uint8_t nr;

	src.data = 0;
	src.sa.bus = busNr;
	src.sa.adr =  adr1 & 0x3f;
	// get (the first if multiple) bit which is set
	// TODO returns 0xff if invalid -> check here
	// or return immediately if cur_latch == 0
	nr = bitnumber();
	if (nr == 0xff) {
		logger.warn(std::format("invalid latch data {}.{}", (int)src.sa.bus, (int)src.sa.adr));
		return 0;
	}
	src.sa.latch = nr;
	if (data[6] == 0xff)
		src.sa.press = 0;
	else {
		/* first two latches are usually output
		* signaled from auto switch. The corresponding latch
		* is not signaled!
		* */
		if (data[6] == 0)
			src.sa.press = 2;
		else if (data[6] > (350 / 32))
			src.sa.press = 1;
		else
			src.sa.press = 0;
	}
	// as /switches/add takes it: 1..8, 11..18 long, 21..28 long started
	logger.verbose(std::format("src {}.{}.{}", (int)src.sa.bus, (int)src.sa.adr, latch_code(src)));

	return src.data;
}

/* Reads out PIO data and checks for dimmer, calls toggle or set
   functions for PIO or dimmer.
 @return true if successfully switched, false in case of an error or
 no action was needed (if switch is already in that state)
*/
bool SwitchHandler::actor_handle(union pio p, enum _pio_mode state)
{
	bool ret = false;

	ds2408* dev = (ds2408*)ow->find(p.da.bus, p.da.adr, 0x29);
	ds->log_event('2',p.da.pio);

	if (dev)
		ret = dev->pin_switch(p.da.pio, state);
	else
		logger.debug("dev not found...");

	return ret;
}

/* latch in cur_latch - bit mask to be converted to bit number
   uses data[1] for actual IO status
   data[6] for press time */
bool SwitchHandler::switchHandle(uint8_t busNr, uint8_t adr1)
{
	union s_adr src;
	size_t i;

	// also takes the latch bit off cur_latch, so dev_alarm() gets to
	// the next one when the switches are masked as well
	src.data = srcData(busNr, adr1);
	// no latch left (srcData() warned): no source to look up
	if (src.data == 0)
		return false;
	input_event(src);
#if 0
	for (i = 0; i < MAX_TIMED_SWITCH; i++) {
	}
#endif
	if (!(mode & MODE_AUTO_SWITCH)) {
		logger.debug(std::format("switches disabled, {}.{}.{} ignored",
			(int)src.sa.bus, (int)src.sa.adr, latch_code(src)));
		return false;
	}
	for (i = 0; i < cache.switches.size(); i++) {
		if (src.data == cache.switches[i].src.data) {
			if (cache.switches[i].disabled) {
				logger.debug(std::format("sw {}.{}.{} -> {}.{}.{} disabled",
					(int)src.sa.bus, (int)src.sa.adr, latch_code(src),
					(int)cache.switches[i].dst.da.bus,
					(int)cache.switches[i].dst.da.adr,
					(int)cache.switches[i].dst.da.pio));
				continue;
			}
			logger.debug(std::format("sw {}.{}.{} -> {}.{}.{}",
				(int)cache.switches[i].src.sa.bus,
				(int)cache.switches[i].src.sa.adr,
				latch_code(cache.switches[i].src),
				(int)cache.switches[i].dst.da.bus,
				(int)cache.switches[i].dst.da.adr,
				(int)cache.switches[i].dst.da.pio
			));
			// on only when its condition allows, off always
			if (!cond_met(cache.switches[i]) && !is_all_off(cache.switches[i].dst) &&
			    !output_on(cache.switches[i].dst)) {
				logger.debug(std::format("sw {}.{}.{} -> {}.{}.{}: not dark, stays off",
					(int)src.sa.bus, (int)src.sa.adr, latch_code(src),
					(int)cache.switches[i].dst.da.bus,
					(int)cache.switches[i].dst.da.adr,
					(int)cache.switches[i].dst.da.pio));
				continue;
			}
			if (is_all_off(cache.switches[i].dst)) {
				all_off();
			} else if (cache.switches[i].secs) {
				switch_timed(cache.switches[i]);
			} else {
				/* toggle io or select levels */
				actor_handle(cache.switches[i].dst, TOGGLE);
				// a plain button decides for good, on or off: a timer
				// some timed button started before is done either way
				timer_stop(cache.switches[i].dst);
			}
		}
	}
	return false;
}

/* The event line of a press (button, motion, contact), whether a
   switch acts on it or not: "input role=motion room=kitchen name=PIR
   dev=Hall pin=3 press=short level=1". press: short, long (released)
   or hold (long, started); level: the sensed level read with it. */
void SwitchHandler::input_event(union s_adr src) const
{
	ds2408* dev = (ds2408*)ow->find(src.sa.bus, src.sa.adr, 0x29);
	int pin = src.sa.latch - 1;

	if (!dev || pin < 0 || pin > 7)
		return;
	// an output's latch is set by its own switching, which out_changed()
	// already logs as "output": no press
	if (dev->pin_is_output(pin))
		return;
	PinInfo p = dev->pin_info(pin);
	logger.event("input" +
		Logger::kv("role", pin_role_str(p.role)) +
		Logger::kv("room", p.room) +
		Logger::kv("name", p.name) +
		Logger::kv("dev", dev->display_name()) +
		Logger::kv("pin", std::to_string(pin)) +
		Logger::kv("press", src.sa.press == 1 ? "long" : src.sa.press == 2 ? "hold" : "short") +
		Logger::kv("level", p.on ? "1" : "0"));
}

bool SwitchHandler::all_disabled() const
{
	return !(mode & MODE_AUTO_SWITCH);
}

void SwitchHandler::all_disabled_set(bool disabled)
{
	if (disabled)
		mode &= ~MODE_AUTO_SWITCH;
	else
		mode |= MODE_AUTO_SWITCH;
}

std::string SwitchHandler::dst_room(union pio dst) const
{
	if (is_all_off(dst))
		return std::string();
	ds2408* dev = (ds2408*)ow->find(dst.da.bus, dst.da.adr, 0x29);

	return dev ? dev->room(dst.da.pio) : std::string();
}

bool SwitchHandler::cond_met(const struct _sw_tbl& sw) const
{
	switch (sw.cond) {
		case SW_COND_DARK:
			return is_dark(dst_room(sw.dst));
		default:
			return true;
	}
}

void SwitchHandler::dark_set(bool dark, const std::string& room)
{
	if (room.empty()) {
		if (this->dark.exchange(dark) != dark)
			logger.info(std::format("astro: {}", dark ? "dark" : "day"));
		return;
	}
	std::lock_guard<std::mutex> lk(dark_mtx);
	auto it = room_dark.find(room);
	if (it == room_dark.end() || it->second != dark)
		logger.info(std::format("{}: {}", room, dark ? "dark" : "day"));
	room_dark[room] = dark;
}

void SwitchHandler::dark_clear(const std::string& room)
{
	std::lock_guard<std::mutex> lk(dark_mtx);
	if (room_dark.erase(room))
		logger.info(std::format("{}: follows astro", room));
}

bool SwitchHandler::is_dark(const std::string& room) const
{
	if (!room.empty()) {
		std::lock_guard<std::mutex> lk(dark_mtx);
		auto it = room_dark.find(room);
		if (it != room_dark.end())
			return it->second;
	}
	return dark;
}

bool SwitchHandler::has_dark(const std::string& room) const
{
	std::lock_guard<std::mutex> lk(dark_mtx);
	return room_dark.contains(room);
}

std::vector<std::string> SwitchHandler::dark_rooms() const
{
	std::lock_guard<std::mutex> lk(dark_mtx);
	std::vector<std::string> rooms;

	for (const auto& r : room_dark)
		rooms.push_back(r.first);
	return rooms;
}

/* Every light off, as writing 0 to /role/light/all does. Their off
   timers are stopped as well, so none of them switches a light off
   later that was switched on again in the meantime. */
void SwitchHandler::all_off()
{
	std::vector<union pio> running;

	{
		std::lock_guard<std::mutex> lk(timers_mtx);
		for (const auto& t : timers) {
			union pio p;
			p.data = t.first;
			running.push_back(p);
		}
	}
	// outside timers_mtx: role() takes the device lock, see there
	for (const auto& p : running) {
		ds2408* dev = (ds2408*)ow->find(p.da.bus, p.da.adr, 0x29);
		if (dev && dev->role(p.da.pio) == PinRole::light)
			timer_stop(p);
	}
	logger.verbose("all lights off");
	// coverity[sleep] - bus mutex must be held
	ow->role_switch(PinRole::light, false);
}

bool SwitchHandler::output_on(union pio dst)
{
	ds2408* dev = (ds2408*)ow->find(dst.da.bus, dst.da.adr, 0x29);

	return dev && dev->pin_is_on(dst.da.pio);
}

/* A press of a timed switch. Off: switches the target on and starts
   its timer - only that starts a timer. On: depends on the switch's
   on_press
   - SW_ON_PRESS_OFF: switches it off (and stops its timer, if any),
     also when something else switched it on
   - SW_ON_PRESS_RETRIGGER: restarts its timer; when something else
     switched it on (no timer runs) it is left on, no timer started */
void SwitchHandler::switch_timed(const struct _sw_tbl& sw)
{
	if (!output_on(sw.dst)) {
		// a timer left over from before it was switched off elsewhere
		// must not decide below
		timer_stop(sw.dst);
		actor_handle(sw.dst, ON);
		timer_start(sw.dst, sw.secs);
		return;
	}
	if (sw.on_press == SW_ON_PRESS_OFF) {
		timer_stop(sw.dst);
		actor_handle(sw.dst, OFF);
		return;
	}
	if (!timer_running(sw.dst)) {
		logger.verbose(std::format("{}.{}.{} already on, no timer",
			(int)sw.dst.da.bus, (int)sw.dst.da.adr, (int)sw.dst.da.pio));
		return;
	}
	// retrigger: stays on, counts from now again
	timer_start(sw.dst, sw.secs);
}

void SwitchHandler::timer_start(union pio dst, uint16_t secs)
{
	std::lock_guard<std::mutex> lk(timers_mtx);
	timers[dst.data] = HrClock::now() + std::chrono::seconds(secs);
	logger.debug(std::format("timer {}.{}.{} off in {}s",
		(int)dst.da.bus, (int)dst.da.adr, (int)dst.da.pio, secs));
}

bool SwitchHandler::timer_stop(union pio dst)
{
	logger.debug(std::format("timer {}.{}.{} off",
		(int)dst.da.bus, (int)dst.da.adr, (int)dst.da.pio));
	std::lock_guard<std::mutex> lk(timers_mtx);
	return timers.erase(dst.data) > 0;
}

bool SwitchHandler::timer_running(union pio dst)
{
	std::lock_guard<std::mutex> lk(timers_mtx);
	return timers.count(dst.data) > 0;
}

int SwitchHandler::timer_remaining(union pio dst) const
{
	std::lock_guard<std::mutex> lk(timers_mtx);
	auto it = timers.find(dst.data);
	if (it == timers.end())
		return -1;
	auto left = std::chrono::duration_cast<std::chrono::seconds>(it->second - HrClock::now()).count();
	return left > 0 ? (int)left : 0;
}

int SwitchHandler::timer_poll(HrClock::time_point now)
{
	std::vector<union pio> expired;

	{
		std::lock_guard<std::mutex> lk(timers_mtx);
		for (auto it = timers.begin(); it != timers.end();) {
			if (now >= it->second) {
				union pio p;
				p.data = it->first;
				expired.push_back(p);
				it = timers.erase(it);
			} else {
				++it;
			}
		}
	}
	// switched outside timers_mtx, see there
	for (const auto& p : expired) {
		logger.verbose(std::format("timer {}.{}.{} expired, off",
			(int)p.da.bus, (int)p.da.adr, (int)p.da.pio));
		actor_handle(p, OFF);
	}
	return (int)expired.size();
}

/* A ds2408 reported its watchdog status: keep the 1-Wire trace that led
   to it, restore what it lost and tell the plugins, so a script can
   hand it the current brightness. */
void SwitchHandler::dev_watchdog(ds2408* dev)
{
	using namespace std::chrono;
	auto now = steady_clock::now();
	auto ago = [&](steady_clock::time_point t) {
		return std::format("{:.1f} s ago",
			duration<double>(now - t).count());
	};
	uint8_t stat;
	steady_clock::time_point prev;
	{
		auto lk = dev->lock();
		stat = dev->data[STAT];
		prev = dev->wdt_seen;
		dev->wdt_seen = now;
	}
	/* the firmware sets 0x88 after a watchdog reset, 0x80 after any
	   other (power-on, brown-out, reset pin), both lose the outputs.
	   A power-on is no fault: the devices were switched on (all of
	   them, when in10dfs starts after a power-up). Restored like the
	   others, but no warning and no trace kept. */
	bool power_on = (stat & STAT_WATCHDOG) == STAT_POWER_ON;
	string msg = std::format("{} on {}! (status {:#04x}",
		power_on ? "Power-on" :
		(stat & STAT_WATCHDOG) == STAT_WATCHDOG ? "Watchdog" : "Reset",
		dev->rom, stat);
	msg += prev == steady_clock::time_point{} ? ", first since start" :
		", previous " + ago(prev);
	// the other ROM of a dual-ROM chip is the same device, what was
	// last done to it may well be what hung it
	for (OwDev* twin : ow->twins(dev)) {
		if (!ds)
			break;
		auto t = ds->last_select(twin->addr);
		msg += std::format(", {} last selected {}", twin->rom,
			t == steady_clock::time_point{} ? "never" : ago(t));
	}
	if (power_on) {
		logger.info(msg + ")");
	} else {
		logger.warn(msg + ")");
		ow->log_save(false);
	}
	if (!dev->watchdog_pending())
		return;
	// coverity[sleep] - the device lock is held for the 1-Wire writes
	dev->watchdog_restore();
	json data;
	{
		auto lk = dev->lock();
		data = json{
			{"bus", dev->bus},
			{"type", dev->type},
			{"rom", dev->rom},
			{"status", stat},
			{"brightness", dev->get_brightness()},
			{"threshold", dev->get_threshold()}
		};
	}
	// outside the device lock, the plugin may well drive the device
	plugins.action(ACT_DEV_WATCHDOG, dev->bus, &data);
}

bool SwitchHandler::dev_alarm(uint8_t bus, uint8_t adr[8])
{
	if (adr[0] == 0x29) {
		uint8_t res, to = 8;
		ds2408* dev = (ds2408*)ow->find(bus, adr[1], 0x29);
		if (!dev) {
			logger.warn(std::format("Wrong Alarm ({:#x}) {}.{} {}", adr[0], bus, adr[1], adr[2]));
			return false;
		}
		logger.debug(std::format("Alarm ({:#x}) {}.{} ({})", adr[0], bus, adr[1], dev->display_name()));
		ds->log_event('1',adr[1]);
		uint8_t stat, press;
		{
			// the read and the copy out as one: data[] is the device's,
			// guarded by its lock. Not held for switching below, which
			// locks the target devices.
			auto lk = dev->lock();
			// also keeps the latches and flags the device; the read
			// resets them on the device, so work on the copy handed
			// back, see alarm_read()
			res = dev->alarm_read(cur_latch);
			stat = dev->data[STAT];
			press = dev->data[PIO_TIME];
		}
		/* fill data for use in switchHandle */
		if (res == 0xaa || res == 0xff) {
			// loop over all set bits
			// cur_latch is reduced by each call to bitnumber
			//logger.verbose(std::format(" -> {} {}", cur_latch, data[5]));
			if (stat & 0x40) {
				/* status in 5 signals a dimming down */
			}
			if (stat & STAT_WATCHDOG) {
				// coverity[sleep] - the restore holds the device lock for its 1-Wire writes
				dev_watchdog(dev);
				// the latches of a device reset by its watchdog mean
				// nothing. After a power-on it raises no alarm for
				// the reset: this one is a button, as any other
				if ((stat & STAT_WATCHDOG) != STAT_POWER_ON)
					return true;
			}
			if (cur_latch == 0xff) {
				logger.warn(std::format("{}: invalid latch data", dev->rom));
				return false;
			}
			while (cur_latch != 0 && to > 0) {
				data[6] = press;
				switchHandle(bus, adr[1]);
				to--;
			}
		}
		return true;
	}
	auto* dev = ow->find(bus, adr[1], adr[0]);
	if (!dev)
		return false;
	dev->alarm = true;
	dev->alarm_poll();

	return true;
}

// FS entries
std::vector<string> SwitchHandler::fs_dir(string& path) const
{
	return fs_table::dir(*this, table, n_table, path);
}

int SwitchHandler::fs_attr(string& path) const
{
	int r = fs_table::attr(*this, table, n_table, path);
	return r == fs_table::NOT_FOUND ? -1 : r;
}

int SwitchHandler::fs_open(string& path) const
{
	int r = fs_table::open(table, n_table, path);
	return r == fs_table::NOT_FOUND ? -ENOENT : r;
}

/* The latch as written in /switches/add: 1..8 short press, 11..18
   long press released, 21..28 long press started (see parse_buf) */
static int latch_code(union s_adr src)
{
	switch (src.sa.press) {
		case 1: return src.sa.latch + 10;
		case 2: return src.sa.latch + 20;
		default: return src.sa.latch;
	}
}

/* "<device name>, <pin name> (latch 3, long)" */
std::string SwitchHandler::src_label(union s_adr src) const
{
	ds2408* dev = (ds2408*)ow->find(src.sa.bus, src.sa.adr, 0x29);
	std::string s = dev ? dev->display_name() + ", " + dev->pin_label(src.sa.latch - 1)
		: std::format("unknown device {}.{}", (int)src.sa.bus, (int)src.sa.adr);

	s += std::format(" (latch {}", (int)src.sa.latch);
	if (src.sa.press == 1)
		s += ", long";
	else if (src.sa.press == 2)
		s += ", long started";
	return s + ")";
}

/* "<device name>, <pin name>" */
std::string SwitchHandler::dst_label(union pio dst) const
{
	if (is_all_off(dst))
		return "all lights off";
	ds2408* dev = (ds2408*)ow->find(dst.da.bus, dst.da.adr, 0x29);

	if (!dev)
		return std::format("unknown device {}.{}", (int)dst.da.bus, (int)dst.da.adr);
	return dev->display_name() + ", " + dev->pin_label(dst.da.pio);
}

/* One line per switch: first how it is added (so it can be copied to
   /switches/add or del as is), then the device and pin names and for
   a timed switch its timing and, while it runs, the target's timer:

   1.2.5 -> 2.2.1 30 0: Hallway, Button (latch 5) -> Stairs, Light (PIO.1), timed 30s, press restarts, off in 12s
*/
std::string SwitchHandler::list_text() const
{
	std::string list = std::format("{} switches, {}{}\n", cache.switches.size(),
		dark ? "dark" : "day", all_disabled() ? ", all disabled" : "");

	for (const auto& sw : cache.switches) {
		list += std::format("{}.{}.{} -> {}.{}.{}",
			(int)sw.src.sa.bus, (int)sw.src.sa.adr, latch_code(sw.src),
			(int)sw.dst.da.bus, (int)sw.dst.da.adr, (int)sw.dst.da.pio);
		if (sw.secs)
			list += std::format(" {} {}", sw.secs, sw.on_press);
		if (sw.cond == SW_COND_DARK)
			list += " dark";
		list += ": " + src_label(sw.src) + " -> " + dst_label(sw.dst);
		if (sw.secs) {
			list += std::format(", timed {}s, press {}", sw.secs,
				sw.on_press == SW_ON_PRESS_OFF ? "off" : "restarts");
			int left = timer_remaining(sw.dst);
			if (left >= 0)
				list += std::format(", off in {}s", left);
		}
		if (sw.cond == SW_COND_DARK) {
			list += ", only when dark";
			// a room's own flag, the header shows the astro flag
			std::string room = dst_room(sw.dst);
			if (!room.empty() && has_dark(room))
				list += std::format(" ({} {})", room, is_dark(room) ? "dark" : "day");
		}
		if (sw.disabled)
			list += ", disabled";
		list += "\n";
	}
	return list;
}

int SwitchHandler::list_size(int) const
{
	return (int)list_text().size();
}

int SwitchHandler::r_list(char* buf, size_t size, bool, int)
{
	std::string list = list_text();

	std::snprintf(buf, size, "%s", list.c_str());
	return std::strlen(buf);
}

int SwitchHandler::fs_read(string& path, char* buf, size_t size, bool uncached)
{
	int r = fs_table::read(*this, table, n_table, path, buf, size, uncached);
	// unmatched (e.g. "add"/"del", both write-only) reads as empty,
	// same as this class's own fs_read() always did
	return r == fs_table::NOT_FOUND ? 0 : r;
}

int SwitchHandler::w_add(const char* buf, size_t size, int)
{
	int start = 0;

	for (size_t i = 0; i < size; i++) {
		if (buf[i] == '\n' || buf[i] == '\0') {
			struct _sw_tbl sw;
			if (parse_buf(std::string_view(&buf[start], i - start), sw)) {
				start = i + 1;
				bool exists = false;
				for (auto& sw_i : cache.switches) {
					if (sw.src.data == sw_i.src.data &&
						sw.dst.data == sw_i.dst.data) {
						// adding it again sets its timing and
						// condition anew
						sw_i.secs = sw.secs;
						sw_i.on_press = sw.on_press;
						sw_i.cond = sw.cond;
						exists = true;
						break;
					}
				}
				if (exists) {
					logger.info(std::format("switch {}.{}.{} -> {}.{}.{} already exists, timing and condition updated",
						(int)sw.src.sa.bus, (int)sw.src.sa.adr, latch_code(sw.src),
						(int)sw.dst.da.bus, (int)sw.dst.da.adr, (int)sw.dst.da.pio));
					continue;
				}
				cache.switches.push_back(sw);
				logger.verbose(std::format("added switch {}.{}.{} -> {}.{}.{}",
					(int)sw.src.sa.bus, (int)sw.src.sa.adr,
					latch_code(sw.src),
					(int)sw.dst.da.bus, (int)sw.dst.da.adr, (int)sw.dst.da.pio));
			}
		}
	}
	return size;
}

int SwitchHandler::w_del(const char* buf, size_t size, int)
{
	int start = 0;
	bool found = false;

	for (size_t i = 0; i < size; i++) {
		if (buf[i] == '\n' || buf[i] == '\0') {
			struct _sw_tbl sw;
			if (parse_buf(std::string_view(&buf[start], i - start), sw)) {
				start = i + 1;
				for (auto it = cache.switches.begin();
					it != cache.switches.end();) {
					const auto& sw_i = *it;
					if (sw.src.data == sw_i.src.data &&
						sw.dst.data == sw_i.dst.data) {
						// remove; erase() invalidates it, so the
						// returned (still valid) iterator must be
						// what we continue from
						it = cache.switches.erase(it);
						logger.verbose(std::format("deleted switch {}.{}.{} -> {}.{}.{}",
							(int)sw.src.sa.bus, (int)sw.src.sa.adr,
							latch_code(sw.src),
							(int)sw.dst.da.bus, (int)sw.dst.da.adr, (int)sw.dst.da.pio));
						found = true;
					} else
						++it; // Only increment if we didn't erase
				}
			}
		}
	}
	if (!found) {
		logger.warn("switch entry not found");
		return 0;
	}
	return size;
}

/* The astro flag, 1 dark, 0 day */
int SwitchHandler::r_dark(char* buf, size_t, bool, int)
{
	return std::sprintf(buf, "%d\n", dark ? 1 : 0);
}

int SwitchHandler::w_dark(const char* buf, size_t size, int)
{
	int v;

	try {
		v = parse_num(buf, size);
	} catch (const std::exception&) {
		return -EINVAL;
	}
	if (v != 0 && v != 1)
		return -EINVAL;
	dark_set(v == 1);
	return size;
}

/* Masks switches, or all of them ("all"): the line of a switch as for
   add/del, one per line. A switch not in the table fails the write,
   the ones before it are done. */
int SwitchHandler::mask(const char* buf, size_t size, bool disable)
{
	std::string_view all(buf, size);

	while (!all.empty() && (std::isspace((unsigned char)all.back()) || all.back() == '\0'))
		all.remove_suffix(1);
	if (all == "all") {
		all_disabled_set(disable);
		logger.info(std::format("all switches {}", disable ? "disabled" : "enabled"));
		return size;
	}
	size_t start = 0;
	for (size_t i = 0; i <= all.size(); i++) {
		if (i < all.size() && all[i] != '\n')
			continue;
		std::string_view line = all.substr(start, i - start);
		start = i + 1;
		struct _sw_tbl sw;
		if (line.empty())
			continue;
		if (!parse_buf(line, sw))
			return -EINVAL;
		bool found = false;
		for (auto& sw_i : cache.switches) {
			if (sw.src.data == sw_i.src.data && sw.dst.data == sw_i.dst.data) {
				sw_i.disabled = disable;
				found = true;
			}
		}
		if (!found) {
			logger.warn(std::format("switch entry not found: {}", line));
			return -ENOENT;
		}
		logger.info(std::format("switch {} {}", line, disable ? "disabled" : "enabled"));
	}
	return size;
}

int SwitchHandler::w_disable(const char* buf, size_t size, int)
{
	return mask(buf, size, true);
}

int SwitchHandler::w_enable(const char* buf, size_t size, int)
{
	return mask(buf, size, false);
}

int SwitchHandler::fs_write(string& path, const char* buf, size_t size)
{
	int r = fs_table::write(*this, table, n_table, path, buf, size);
	// unmatched (e.g. "list", read-only) silently accepts the write,
	// same as this class's own fs_write() always did
	return r == fs_table::NOT_FOUND ? (int)size : r;
}
