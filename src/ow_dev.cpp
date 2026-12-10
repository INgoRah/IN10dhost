#include <cstring>
#include <format>
#include <fstream>
#include <iostream>
#include <string>
#include <fuse3/fuse.h>
#include <algorithm> // for std::max,min...
#include "parse.h"
#include "main.h"
#include "fs.h"
#include "ow_devices.h"
#include "ow_dev.h"
#include "plugins.h"

extern Plugins plugins;

static struct filetype generic[] = {
	{ "id", 3 },
	{ "status", 1 },
	{ "name", 1 },
	{ "info", 1 },
	{ "poll", 5 },
	{ "room", 1 },
};

OwDev::DevLock::DevLock(const OwDev& d) : dev(d)
{
	dev.dev_mtx.lock();
	dev.lock_depth++;
}

OwDev::DevLock::~DevLock()
{
	std::vector<json> out, warn;

	if (--dev.lock_depth == 0) {
		out.swap(dev.pending);
		warn.swap(dev.pending_warn);
	}
	dev.dev_mtx.unlock();
	// outside the lock, see notify_change(). A destructor must not throw
	// (it would terminate the daemon): Plugins::action() already catches
	// what the plugins throw, this catches the rest (allocation, its own
	// logging). Such an event is lost, the device is not affected.
	for (const auto& data : out) {
		try {
			plugins.action(ACT_DEV_CHANGE, 0, &data);
		}
		catch (...) {
			try {
				logger.error("device change notification failed");
			}
			catch (...) {
			}
		}
	}
	for (const auto& data : warn) {
		try {
			plugins.action(ACT_DEV_WARN, data.value("bus", 0), &data);
		}
		catch (...) {
			try {
				logger.error("device warning notification failed");
			}
			catch (...) {
			}
		}
	}
}

void OwDev::notify_change(json data) const
{
	{
		auto lk = lock();
		pending.push_back(std::move(data));
	}
	// sent right here unless an outer lock is still held, then by that
}

void OwDev::notify_warn(const char* kind, const std::string& msg) const
{
	{
		auto lk = lock();
		pending_warn.push_back(json{
			{"bus", bus},
			{"type", type},
			{"rom", rom},
			{"kind", kind},
			{"msg", msg}
		});
	}
	// sent right here unless an outer lock is still held, then by that
}

OwDev::OwDev(std::string rom)
{
	this->rom = std::move(rom);
	poll_interval = 0;
	id = 0;
	update();
	state = DS_CREATED;
}

json OwDev::to_json() const
{
	auto lk = lock();
	json j{
		{"type", type},
		{"bus", bus},
		{"rom", rom},
		{"id", id},
		{"name", name},
		{"poll", poll_interval},
	};
	if (!room.empty())
		j["room"] = room;
	if (stale)
		j["stale"] = true;
	return j;
}

void OwDev::from_json(const json& j)
{
	auto lk = lock();
	j.at("bus").get_to(bus); // TODO throw exception if bus is out of range
	j.at("rom").get_to(rom);
	j.at("id").get_to(id);
	j.at("name").get_to(name);
	j.at("type").get_to(type);
	if (j.contains("poll"))
		j.at("poll").get_to(poll_interval);
	room = room_parse(j.value("room", "")).value_or("");
	stale = j.value("stale", false);
}

// Dow-CRC using polynomial X^8 + X^5 + X^4 + X^0
// Tiny 2x16 entry CRC table created by Arjen Lentz
// See http://lentz.com.au/blog/calculating-crc-with-a-tiny-32-entry-lookup-table
static const uint8_t dscrc2x16_table[] = {
	0x00, 0x5E, 0xBC, 0xE2, 0x61, 0x3F, 0xDD, 0x83,
	0xC2, 0x9C, 0x7E, 0x20, 0xA3, 0xFD, 0x1F, 0x41,
	0x00, 0x9D, 0x23, 0xBE, 0x46, 0xDB, 0x65, 0xF8,
	0x8C, 0x11, 0xAF, 0x32, 0xCA, 0x57, 0xE9, 0x74
};

// Compute a Dallas Semiconductor 8 bit CRC. These show up in the ROM
// and the registers.  (Use tiny 2x16 entry CRC table)
uint8_t OwDev::crc8(const uint8_t *addr, uint8_t len)
{
	uint8_t crc = 0;

	while (len--) {
		crc = *addr++ ^ crc;  // just re-using crc as intermediate
		crc = dscrc2x16_table[crc & 0x0f] ^
		dscrc2x16_table[16 + ((crc >> 4) & 0x0f)];
	}

	return crc;
}

string OwDev::canonical_rom(string rom, uint8_t* addr)
{
	uint8_t a[8] = {};

	// Check if the string is long enough and doesn't already have the dot
	if (rom.length() >= 2 && rom[2] != '.')
		rom.insert(2, ".");
	// a short one (a broken config) reads as zeroes, not as an
	// exception from substr()
	auto byte = [&rom](size_t pos) {
		return pos < rom.size()
			? (uint8_t)std::strtoul(rom.substr(pos, 2).c_str(), nullptr, 16) : 0;
	};
	a[0] = byte(0);
	for (int i = 1, pos = 3; i < 7; i++, pos += 2)
		a[i] = byte(pos);
	a[7] = crc8(a, 7);
	if (addr)
		std::memcpy(addr, a, sizeof(a));

	return std::format("{:02X}.{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}",
		a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
}

void OwDev::update()
{
	rom = canonical_rom(rom, addr);
	string s = rom;
	s.erase(2, 1);
	rom_code = std::strtoull(s.c_str(), nullptr, 16);
	if (id == 0)
		id = addr[1];
}

// Called after scan/load, before any device's begin(); no hardware
// access here. Guarded by `state` so repeated calls (e.g. a live bus
// rescan revisiting an already-known device) only take effect once -
// and, critically, never downgrade an already-DS_RUNNING device's state
// back to DS_INIT, which would defeat begin()'s own once-only guard.
void OwDev::init()
{
	auto lk = lock();
	if (state == DS_RUNNING)
		return;
	update();
	state = DS_INIT;
}

void OwDev::begin(DS2482 *ds, bool soft)
{
	auto lk = lock();

	// coverity[missing_lock] - set once at bring-up, under the device lock
	this->ds = ds;
	if (state == DS_RUNNING || state == DS_STALE)
		return;
	begin(soft);
	state = DS_RUNNING;
};

bool OwDev::set_stale(bool on)
{
	auto lk = lock();
	if (stale.exchange(on) == on)
		return false;
	if (on)
		logger.warn(std::format("{} on bus {} is stale, not polled", rom, bus));
	else
		logger.info(std::format("{} on bus {} is no longer stale", rom, bus));
	// sent once the device is unlocked, see notify_change()
	notify_change(json{
		{"bus", bus},
		{"type", type},
		{"rom", rom},
		{"state", on ? "stale" : "running"}
	});
	return true;
}

void OwDev::unplug()
{
	auto lk = lock();
	removed = true;
	logger.info(std::format("{} on bus {} is unplugged", rom, bus));
	notify_change(json{
		{"bus", bus},
		{"type", type},
		{"rom", rom},
		{"state", "unplugged"}
	});
}

// "Is it due" query: -1 no polling configured, 0 not due yet, 1 due
// now. When due, also advances last_poll to schedule the next poll -
// so this may only be called once per cycle. OwDevices::dev_poll()
// calls this to decide whether to call poll() at all; poll() is only
// ever called once this has just returned 1, so poll() implementations
// (and this default) never need to check it themselves.
int OwDev::poll_check()
{
	auto lk = lock();
	if (poll_interval == 0)
		// no polling
		return -1;
	if (HrClock::now() - last_poll >= std::chrono::milliseconds(poll_ms())) {
		last_poll = HrClock::now();
		return 1;
	}

	// not due yet
	return 0;
}

// Default poll(): only ever called once poll_check() has just
// returned 1, so device types with nothing to actively refresh on a
// timer (e.g. ds2408, whose PIO state is read/written on demand, not
// polled) have nothing more to do here. Device types that DO need to
// do something (ds1820, ds2450) override this to perform the action.
int OwDev::poll()
{
	return 1;
}

int OwDev::poll_next()
{
	auto lk = lock();
	if (poll_interval == 0)
		// no polling
		return -1;

	auto now = HrClock::now();
	auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_poll).count();

	return std::max((int)0, (int)(poll_ms() - diff));
}

int OwDev::fs_attr(std::string& path) const
{
	auto lk = lock();
	if (path.length() == 0)
		return 0;
	for (const auto& s : generic) {
		if (path.find(s.name) != std::string::npos) {
			if (strcmp(s.name, "name") == 0)
				return display_name().length();
			if (strcmp(s.name, "room") == 0)
				return room.length() + 1;
			return s.suglen;
		}
	}
	// rom level
	return 0;
}

int OwDev::fs_open(std::string& path) const
{
	(void)path;

	return 0;
}

std::vector<std::string> OwDev::fs_dir(string& path) const
{
	std::vector<std::string> dir;
	(void)path;

	for (const auto& s : generic) {
		dir.push_back(s.name);
	}

	return dir;
}

int OwDev::fs_read(string& path, char* buf, size_t size, bool uncached)
{
	auto lk = lock();
	(void)uncached;

	if (path == "room") {
		std::snprintf(buf, size, "%s\n", room.c_str());
		return std::strlen(buf);
	}
	if (path.find("name") != string::npos) {
		// the rom while no name was given
		std::snprintf(buf, size, "%s", display_name().c_str());
		return std::strlen(buf);
	}
	if (path.find("id") != string::npos) {
		std::sprintf(buf, "%d", id);
		return std::strlen(buf);
	}
	if (path.find("poll") != string::npos) {
		std::sprintf(buf, "%d", poll_interval);
		return std::strlen(buf);
	}

	return 0;
}

int OwDev::fs_write(string& path, const char* buf, size_t size)
{
	auto lk = lock();
	if (path == "room") {
		std::string v(buf, size);
		while (!v.empty() && std::isspace((unsigned char)v.back()))
			v.pop_back();
		auto r = room_parse(std::move(v));
		if (!r)
			return -EINVAL;
		room = *r;
		return size;
	}
	if (path.find("name") != string::npos) {
		name.assign(buf, size - 1); // Exclude \n terminator
	}
	if (path.find("id") != string::npos) {
		try {
			id = (uint8_t)parse_num(buf, size);
		} catch (const std::exception& e) {
			logger.warn("Invalid id value: " + std::string(buf));
			return -1;
		}
	}
	if (path.find("poll") != string::npos) {
		try {
			poll_interval = (uint16_t)parse_num(buf, size);
		} catch (const std::exception& e) {
			logger.warn("Invalid poll value: " + std::string(buf));
			return -1;
		}
	}

	return size;
}
