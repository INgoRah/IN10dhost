#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>
#include <iostream>
#include <set>
#include <string>
#include <system_error> // for std::system_error in alarmHandler()
#include <algorithm> // for std::max,min...
#include <fuse3/fuse.h>
#include "main.h"
#include "fs.h"
#include "ow_devices.h"
#include "ds1820.h"
#include "ds2408.h"
#include "ds2450.h"
#include "ard_i2c.h"
#include "plugins.h"

#include "nlohmann/json.hpp"

using json = nlohmann::json;

Plugins plugins;
Config cache;
extern SwitchHandler swHdl;

struct Device {
	long long unsigned int romCode;
	OwDev* dev;
};

std::array<Device, 30> dev_list;
size_t deviceCount = 0;

/* part of switch handler */
extern void to_json(json& j, const _sw_tbl& b);
extern void from_json(const json& j, _sw_tbl& b);

void to_json(json& j, const Bus& b) {
	j = json{
		{"id", b.id},
		{"dev_count", b.dev_count}
	};
}

void from_json(const json& j, Bus& b) {
	try {
		j.at("id").get_to(b.id);
		j.at("dev_count").get_to(b.dev_count);
	}
	catch (const std::exception& e) {
		printf("cannot read bus\n");
	}
}

void to_json(json& j, const Config& c) {
	j = json {
		{"version", 1},
		{"poll", c.poll},
		{"save_interval", c.save_interval},
		{"bus_count", c.bus_count},
		{"busses", c.busses},
		{"switches", c.switches},
		{"switches_disabled", swHdl.all_disabled()}
	};
	j["devices"] = json::array();
	for (const auto& dev : c.devices) {
		if (!dev->removed)
			j["devices"].push_back(dev->to_json());
	}
}

/* =========================
   Factory (polymorphic creation)
   ========================= */

#define RETURN_DEVICE(type_str, dev_type) \
	do { \
		if (type == (type_str)) { \
			auto dev = std::make_unique<dev_type>(); \
			if (dev) \
				dev->from_json(j); \
			return dev; \
		} \
	} while (0)

std::unique_ptr<OwDev> make_device_from_json(const json& j) {
	const std::string type = j.at("type").get<std::string>();

	RETURN_DEVICE("ds2408", ds2408);
	RETURN_DEVICE("ds1820", ds1820);
	RETURN_DEVICE("ds2450", ds2450);
	RETURN_DEVICE("ard_i2c", Ard_i2c);
	// coming here means that the device is not supported
	throw std::runtime_error("Unknown device type: " + type);
}

void from_json(const json& j, Config& c) {
	c.version = j.at("version").get<int>();
	c.bus_count = j.at("bus_count").get<int>();
	j.at("busses").get_to(c.busses);
	if (j.contains("switches"))
		j.at("switches").get_to(c.switches);
	// the switches' own mask goes with them, the global one is the
	// switch handler's
	swHdl.all_disabled_set(j.value("switches_disabled", false));
	c.devices.clear();

	for (const auto& jdev : j.at("devices")) {
		c.devices.push_back(make_device_from_json(jdev));
	}
	if (j.contains("poll"))
		c.poll = j.at("poll").get<int>();
	if (j.contains("save_interval"))
		c.save_interval = j.at("save_interval").get<int>();
}

OwDevices::~OwDevices() {
	try {
		plugins.cleanup();
	}
	catch (const std::exception& e) {
		logger.error("Exception in plugins.cleanup: " + std::string(e.what()));
	}
}

void OwDevices::init()
{
	cache.version = 1;
	for (size_t i = 0; i < dev_list.size(); ++i) {
		dev_list[i].romCode = 0;
		dev_list[i].dev = nullptr;
	}
	deviceCount = 0;
	cache.devices.clear();
	init_busses();
	last_sec = HrClock::now();
	last_alarm_poll = last_sec;
}

void OwDevices::begin(bool soft)
{
    if (!ds->init()) {
        printf("Failed to initialize DS2482\n");
		return;
	}
#ifdef USE_I2C_EXCLUSIVE
	ds->resetDev();
	ds->configureDev(DS2482_CONFIG_APU);
#endif
	// bus controller is up; safe to start hardware access on every
	// already-loaded device (init() has already run on all of them)
	for (auto& dev : cache.devices)
		if (!dev->removed)
			dev->begin(ds, soft);
	// devices are up and usable, see ACT_READY in plugin.h
	plugins.action(ACT_READY, 0);
}

/* Handles the resets the register reads found, see
   SwitchHandler::dev_watchdog(). Returns how many there were, power_on
   how many of them by power-on. */
int OwDevices::resets_handle(int* power_on)
{
	int n = 0;

	for (auto& dev : cache.devices) {
		auto* d = dynamic_cast<ds2408*>(&*dev);
		if (!d || !d->watchdog_pending())
			continue;
		n++;
		if (power_on && d->power_on())
			(*power_on)++;
		// coverity[sleep] - the restore holds the device lock for its 1-Wire writes
		swHdl.dev_watchdog(d);
	}
	return n;
}

void OwDevices::init_busses()
{
	cache.busses.clear();
	cache.bus_count = MAX_BUS;
	for (int bus = 0;bus < MAX_BUS; bus++)
		cache.busses.push_back(Bus{bus, 0, {}});
}

int OwDevices::log_dump(char* buf, size_t size)
{
	return ds->log_dump(buf, size);
}

/* traces kept by log_save(), older ones are removed */
#define LOG_KEEP 20
/* minimum time between two not forced log_save() calls */
#define LOG_SAVE_MIN_SECS 60

/* log_dir, created if needed, else $HOME; empty if neither works */
static std::filesystem::path log_target(const std::string& log_dir)
{
	std::error_code ec;

	if (!log_dir.empty()) {
		std::filesystem::create_directories(log_dir, ec);
		if (std::filesystem::is_directory(log_dir, ec) &&
		    ::access(log_dir.c_str(), W_OK) == 0)
			return log_dir;
	}
	const char* home = std::getenv("HOME");
	if (home && *home && ::access(home, W_OK) == 0)
		return home;
	return {};
}

/* "20261011-081203" in local time */
static std::string file_stamp()
{
	time_t now = ::time(nullptr);
	struct tm tm;
	char buf[32];

	localtime_r(&now, &tm);
	strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
	return buf;
}

std::string OwDevices::log_save(bool force)
{
	std::lock_guard<std::mutex> lock(log_mtx);
	auto now = HrClock::now();

	if (!force && last_log_save != HrClock::time_point{} &&
	    now - last_log_save < std::chrono::seconds(LOG_SAVE_MIN_SECS)) {
		logger.verbose("1-Wire trace saved recently, skipped");
		return {};
	}
	std::filesystem::path dir = log_target(log_dir);
	if (dir.empty()) {
		logger.error(std::format("no writable directory for the 1-Wire trace ({})", log_dir));
		return {};
	}

	std::vector<char> buf(DS2482::log_size());
	// never empty, there is always the VCD header
	int n = ds->log_dump(buf.data(), buf.size());
	std::filesystem::path file = dir / ("1wire-" + file_stamp() + ".vcd");
	std::ofstream out(file, std::ios::binary | std::ios::trunc);
	out.write(buf.data(), n);
	out.close();
	if (!out) {
		logger.error("cannot write 1-Wire trace " + file.string());
		return {};
	}
	last_log_save = now;
	logger.info("1-Wire trace saved to " + file.string());

	// keep the newest LOG_KEEP, the names sort by time
	std::vector<std::filesystem::path> old;
	std::error_code ec;
	for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
		std::string name = e.path().filename().string();
		if (name.starts_with("1wire-") && name.ends_with(".vcd"))
			old.push_back(e.path());
	}
	if (old.size() > LOG_KEEP) {
		std::sort(old.begin(), old.end());
		for (size_t i = 0; i < old.size() - LOG_KEEP; i++)
			std::filesystem::remove(old[i], ec);
	}
	return file.string();
}

void OwDevices::load(const std::string& path) {
	json j;
	data_path = path;
	// the save timer counts from the start
	last_save_tick = HrClock::now();
	std::ifstream file(path);
	if (!file) {
		throw std::runtime_error("Cannot open config file: " + path);
	} else {
		file >> j;
		cache = j.get<Config>();
		if (cache.bus_count != MAX_BUS)
			init_busses();
		if (j.contains("plugins")) {
			plugins.load(j["plugins"]);
		}
		logger.info(std::format("Loaded config: version {}, devices {}",
			cache.version,
			(unsigned int)cache.devices.size()));
	}
	if (j.contains("log")) {
		int log;
		log = j.at("log").get<int>();
		logger.set_level((LogLevel)log);
	}
	// init() every loaded device first (no hardware access), then only
	// once all of them are initialized start hardware access via begin()
	for (auto& dev : cache.devices) {
		dev->init();
	}
	update_data();
	plugins.action(ACT_INITIALIZED, 0); // loaded
}

int OwDevices::save(const std::string& path) {
	std::lock_guard<std::mutex> lock(save_mtx);
	cache.version = 1;
	// this is just for information and not used in the system
	for (auto& b : cache.busses)
		b.dev_count = b.devices.size();
	json j = cache;
	j["log"] = (int)logger.get_level();
	try {
		json j_plugins = plugins.save();
		j["plugins"] = j_plugins;
	}
	catch (const std::exception& e) {
		logger.error("Cannot save plugins");
	}
	std::string text = j.dump(4); // pretty-print with 4-space indentation
	text += "\n";

	// the safe pattern: never write the config file in place
	std::string tmp = path + ".tmp";
	int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		int err = errno;
		logger.error(std::format("cannot save config {}: {}", tmp, strerror(err)));
		return -err;
	}
	const char* p = text.data();
	size_t left = text.size();
	int err = 0;
	while (left > 0) {
		ssize_t n = ::write(fd, p, left);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			err = errno;
			break;
		}
		p += n;
		left -= n;
	}
	// on the disk before it replaces the old file
	if (!err && ::fsync(fd) != 0)
		err = errno;
	if (::close(fd) != 0 && !err)
		err = errno;
	if (!err && ::rename(tmp.c_str(), path.c_str()) != 0)
		err = errno;
	if (err) {
		logger.error(std::format("cannot save config {}: {}", path, strerror(err)));
		::unlink(tmp.c_str());
		return -err;
	}
	// and the rename itself
	std::string dir = std::filesystem::path(path).parent_path().string();
	int dfd = ::open(dir.empty() ? "." : dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dfd >= 0) {
		::fsync(dfd);
		::close(dfd);
	}
	saved_at = std::chrono::system_clock::now();
	logger.debug("config saved to " + path);
	return 0;
}

int OwDevices::save()
{
	if (data_path.empty()) {
		logger.warn("no config file to save to");
		return -ENOENT;
	}
	return save(data_path);
}

int OwDevices::save_poll(HrClock::time_point now)
{
	int secs = cache.save_interval;

	if (secs <= 0)
		return 0;
	if (now - last_save_tick < std::chrono::seconds(secs))
		return 0;
	last_save_tick = now;
	return save() == 0 ? 1 : 0;
}

std::chrono::system_clock::time_point OwDevices::last_saved()
{
	std::lock_guard<std::mutex> lock(save_mtx);
	return saved_at;
}

void OwDevices::add_device(OwDev* dev)
{
	// find position where it belongs
	auto it = std::lower_bound(dev_list.begin(), dev_list.begin() + deviceCount, dev->rom_code,
		[](const Device& d, uint64_t code) {
			return d.romCode < code;
		});
	// check if it already exists
	if (it != dev_list.begin() + deviceCount && it->romCode == dev->rom_code) {
		// exists
		return;
	}

	// Array full ?
	if (deviceCount >= dev_list.size()) return;
	// Put element at the right position
	// pretty fast with 30 elements
	size_t index = std::distance(dev_list.begin(), it);
	if (index < deviceCount) {
		std::move_backward(dev_list.begin() + index, dev_list.begin() + deviceCount,
						   dev_list.begin() + deviceCount + 1);
	}

	dev_list[index].romCode = dev->rom_code;
	dev_list[index].dev = dev;

	deviceCount++;
}

OwDev* OwDevices::find(uint64_t targetCode) {
	auto it = std::lower_bound(dev_list.begin(), dev_list.begin() + deviceCount, targetCode,
		[](const Device& d, uint64_t code) {
			return d.romCode < code;
		});

	if (it != dev_list.begin() + deviceCount && it->romCode == targetCode) {
		OwDev* dev = it->dev;
		if (dev)
			return dev;
	}
	return nullptr;
}

OwDev* OwDevices::find(const string& rom) {
	string s = rom;
	if (rom.find(".") == 2)
		s = s.erase(2, 1);
	long long unsigned int v = std::strtoull(s.c_str(), nullptr, 16);
	return find(v);
}

OwDev* OwDevices::find(uint8_t bus, uint8_t id, uint8_t type)
{
	for (size_t i = 0; i < deviceCount; ++i) {
		if (((dev_list[i].romCode >> (6 * 8)) & 0xFF) == id) {
			OwDev* dev = dev_list[i].dev;
			if (dev->bus == bus) {
				if (type == 0xff)
					return dev;
				else if (((dev_list[i].romCode >> (7 * 8)) & 0xFF) == type)
					return dev;
			}
		}
	}
	return nullptr;
}

std::vector<OwDev*> OwDevices::twins(const OwDev* dev)
{
	std::vector<OwDev*> res;
	for (size_t i = 0; i < deviceCount; ++i) {
		OwDev* d = dev_list[i].dev;
		if (d && d != dev && d->addr[0] != dev->addr[0] &&
		    std::equal(d->addr + 1, d->addr + 7, dev->addr + 1))
			res.push_back(d);
	}
	return res;
}

IDev* OwDevices::get_dev(uint64_t targetCode)
{
	OwDev* dev = find(targetCode);
	return static_cast<IDev*>(dev);
}

// called after scan or load to
// update the caches, no access is done
void OwDevices::update_data()
{
	int bus;
	if (cache.busses.size() != MAX_BUS)
		init_busses();
	for (bus = 0;bus < MAX_BUS; bus++)
		cache.busses[bus].devices.clear();
	deviceCount = 0;
	logger.log(LogLevel::DEBUG, std::to_string(cache.devices.size()) + " devices ");
	for (auto it = cache.devices.begin(); it != cache.devices.end(); ) {
		try {
			auto& dev = *it;

			// unplugged: kept, see OwDev::removed, but not looked up
			if (dev->removed) {
				++it;
				continue;
			}
			if (find(dev->rom_code)) {
				logger.warn("duplicated dev " + dev->rom + " with " + std::to_string(dev->rom_code));
				it = cache.devices.erase(it); // Erase returns the NEXT valid iterator
				continue;
			}
			cache.busses[dev->bus].devices.push_back(it->get());
			add_device(it->get());
			++it; // Only increment if we didn't erase
		} catch (const std::exception& e) {
			logger.error("Error processing device: " + std::string(e.what()));
			++it;
		} catch (...) {
			logger.error("Unknown error processing device");
			++it;
		}
	}
	logger.log(LogLevel::DEBUG, "update, busses=" + std::to_string(cache.busses.size()) + " = " + std::to_string(deviceCount) + " devices ");
}

// called after scan to creat a device if needed and
// add it to the caches
void OwDevices::update_device(int bus, string rom) {
	// the ROM the device will carry: the duplicate check must use it,
	// a wrong CRC would otherwise never match the device made before
	string canon = OwDev::canonical_rom(rom);
	if (rom.size() == canon.size() && strcasecmp(rom.c_str(), canon.c_str()) != 0)
		logger.warn(std::format("device {}: CRC wrong, taken as {}", rom, canon));
	rom = std::move(canon);
	if (OwDev* known = find(rom)) {
		logger.verbose(std::format("device {} already found", rom));
		// found by a search, so it answers again
		known->set_stale(false);
		return;
	}
	OwDev* dev = nullptr;
	const string family = rom.substr(0, 2);
	// "factory" for different devices; the matching one takes the rom
	if (family == "29") {
		auto& p = cache.devices.emplace_back(std::make_unique<ds2408>(std::move(rom)));
		dev = p.get();
	} else if (family == "28") {
		auto& p = cache.devices.emplace_back(std::make_unique<ds1820>(std::move(rom)));
		dev = p.get();
	} else if (family == "20") {
		auto& p = cache.devices.emplace_back(std::make_unique<ds2450>(std::move(rom)));
		dev = p.get();
	} else if (family == "AD") {
		auto& p = cache.devices.emplace_back(std::make_unique<Ard_i2c>(std::move(rom)));
		dev = p.get();
	} else {
		// here, before any branch above took the rom
		printf("unknown device %s\n", rom.c_str());
		// TODO create generic device to at least show it in the list
		// issue ...
		return;
	}
	dev->bus = bus;
	// no hardware access here - just config/state normalization and
	// registration, so this device is findable via add_device()
	// below. search()'s closing begin() sweep is what actually
	// brings this (and only this, thanks to its state guard) device
	// up afterwards.
	dev->init();
	logger.verbose(std::format("adding device {}", dev->rom));
	add_device(dev);
	// TODO update the bus cache as well
}

int OwDevices::set_stale(const string& rom, bool on)
{
	OwDev* dev = find(OwDev::canonical_rom(rom));

	if (!dev)
		return -ENOENT;
	dev->set_stale(on);
	return 0;
}

int OwDevices::unplug(const string& rom)
{
	OwDev* dev = find(OwDev::canonical_rom(rom));

	if (!dev)
		return -ENOENT;
	dev->unplug();
	// rebuilds the lookups and the bus lists without it
	update_data();
	return 0;
}

std::vector<OwDev*> OwDevices::list_devices(int bus)
{
	// before the busses are set up (or a bus out of range): none, not
	// a read past the vector
	if (bus < 0 || (size_t)bus >= cache.busses.size())
		return {};
	return cache.busses[bus].devices;
}

std::vector<PinInfo> OwDevices::pins(PinRole role)
{
	std::vector<PinInfo> out;

	for (int bus = 0; bus < bus_count(); bus++) {
		for (OwDev* dev : list_devices(bus)) {
			if (auto* d = dynamic_cast<ds2408*>(dev))
				d->pins_get(out, role);
		}
	}
	return out;
}

std::vector<TempInfo> OwDevices::temps()
{
	std::vector<TempInfo> out;

	for (int bus = 0; bus < bus_count(); bus++) {
		for (OwDev* dev : list_devices(bus)) {
			auto* d = dynamic_cast<ds1820*>(dev);
			if (!d)
				continue;
			TempInfo t;
			t.rom = d->rom;
			t.name = d->display_name();
			{
				auto lk = d->lock();
				t.room = d->room;
			}
			t.ok = d->temp_get(t.temp);
			if (!d->hum_get(t.hum))
				t.hum = -1;
			t.stale = d->stale;
			t.window = d->window_get();
			out.push_back(std::move(t));
		}
	}
	return out;
}

std::vector<MeterInfo> OwDevices::meters()
{
	std::vector<MeterInfo> out;

	for (int bus = 0; bus < bus_count(); bus++) {
		for (OwDev* dev : list_devices(bus)) {
			auto* d = dynamic_cast<Ard_i2c*>(dev);
			if (!d)
				continue;
			MeterInfo m;
			m.rom = d->rom;
			m.name = d->display_name();
			m.seen = d->meter_get(m.power, m.total);
			d->meter_days(m.today, m.today_partial, m.yesterday, m.yesterday_partial);
			out.push_back(std::move(m));
		}
	}
	return out;
}

std::vector<PinInfo> OwDevices::room_pins(const std::string& room)
{
	std::vector<PinInfo> out;

	for (int bus = 0; bus < bus_count(); bus++) {
		for (OwDev* dev : list_devices(bus)) {
			if (auto* d = dynamic_cast<ds2408*>(dev))
				d->room_pins_get(out, room);
		}
	}
	return out;
}

std::vector<std::string> OwDevices::rooms()
{
	std::set<std::string> all;

	for (const auto& p : room_pins())
		all.insert(p.room);
	for (auto& r : swHdl.dark_rooms())
		all.insert(std::move(r));
	// a room with a temperature sensor only, for its window file
	for (auto& t : temps())
		if (!t.room.empty())
			all.insert(t.room);
	return std::vector<std::string>(all.begin(), all.end());
}

bool OwDevices::window_open(const std::string& room)
{
	for (const auto& t : temps())
		if (t.window && t.room == room)
			return true;
	return false;
}

void OwDevices::dark_set(bool dark, const std::string& room)
{
	swHdl.dark_set(dark, room);
}

void OwDevices::dark_clear(const std::string& room)
{
	swHdl.dark_clear(room);
}

bool OwDevices::is_dark(const std::string& room)
{
	return swHdl.is_dark(room);
}

int OwDevices::role_switch(PinRole role, bool on)
{
	int failed = 0;

	for (int bus = 0; bus < bus_count(); bus++) {
		for (OwDev* dev : list_devices(bus)) {
			// coverity[sleep] - bus mutex must be held
			if (auto* d = dynamic_cast<ds2408*>(dev))
				failed += d->role_switch(role, on);
		}
	}
	if (failed)
		logger.warn(std::format("{} {} could not be switched {}", failed,
			pin_role_str(role), on ? "on" : "off"));
	return failed;
}

// search devs
void OwDevices::search(bool mode)
{
	char buf[18];
	int pos;
	uint8_t bus;
	bool ret;
#ifdef USE_I2C
	uint8_t adr[8];
	uint8_t res = 0;
#endif

	for (bus = 0; bus < 4; bus++) {
		// coverity[sleep] - bus mutex must be held for the whole scan of
		// this bus (potentially many devices deep)
		std::lock_guard<std::mutex> lock(ds->mtx);
		ret = ds->selectChannel(bus);
		if (!ret) {
			logger.error(std::format("bus {} not present", bus));
			continue;
		}
		ds->reset_search();
#ifdef USE_I2C
		// coverity[sleep] - bus mutex must be held
		while (ds->search(adr, mode)) {
				res++;
				if (mode) {
					sprintf(buf, "%02X.", adr[0]);
					pos = 3;
					for (int j = 1; j < 8; j++) {
						sprintf(&buf[pos], "%02X", adr[j]);
						pos += 2;
					}
					assert (pos < (int)sizeof(buf));
					update_device(bus, buf);
				}
		}
#endif
	}
	if (!mode)
		return;
#ifndef USE_I2C
	(void)mode;
	uint8_t  adrt[8] = { 0x28, 0x5, 0x1, 0xFA, 0xFE, 0x66, 0x77, 0xC6};
	sprintf(buf, "%02X.", adrt[0]);
	pos = 2;
	for (int j = 1; j < 7; j++) {
		sprintf(&buf[pos], "%02X", adrt[j]);
		pos += 2;
	}
	update_device(1, buf);
	update_device(0, "29.0200FDFF6677F8");
	update_device(0, "29.0500FAFF6677FB");
	update_device(1, "29.0701F8FE6677F4");
	update_device(1, "29.0701F8FE6677F5");
#endif
	// dummy device for arduino
	update_device(0, "AD.0900F8FF6677E2");
	update_data();
	// Every device discovered before has already been begin()'d
	// Now also make sure, that new discovered devices are begin'd
	begin();

	return;
}

int OwDevices::poll_time()
{
	int next_timeout = 60 * 1000; // 60 seconds
	auto now = HrClock::now();
	auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_sec).count();
	if (elapsed >= 1000) {
		// time to poll now
		return 0;
	}
	// return remaining time in ms for the second timer
	int sec = (int)(1000 - elapsed);

	// check all devices for polling
	for (auto& dev : cache.devices) {
		if (dev->stale || dev->removed)
			continue;
		int next = dev->poll_next();
		if (next == 0) {
			logger.verbose(std::format("Device polling {:#x}.{:#x}..", dev->addr[0], dev->addr[1]));
			return 0; // time to poll now
		}
		if (next > 0 && next < next_timeout)
	        next_timeout = std::min(next_timeout, next);
    }
	if (next_timeout == 60 * 1000)
		// no device needs polling, return the seconds
		return sec;
	return std::min(next_timeout, sec);
}

int OwDevices::dev_poll()
{
	int ret = -1;
	int cnt = 0;
	// check if seconds timer is up
	auto now = HrClock::now();
	auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_sec).count();
	if (elapsed >= 1000) {
		last_sec = now;
		cnt = plugins.action(ACT_PERIODIC_SECOND);
		// the event lines and points of the last second
		plugins.events_deliver();
		ds->log_event('3',cnt);
		// off timers of timed switches, 1 second resolution
		swHdl.timer_poll();
		// energy of the hour/day for the power meters
		std::time_t t = std::time(nullptr);
		for (auto& dev : cache.devices)
			if (auto* m = dynamic_cast<Ard_i2c*>(dev.get()); m && !dev->removed)
				m->energy_tick(t);
		save_poll(now);
	}
	for (auto& dev : cache.devices) {
		if (dev->stale || dev->removed)
			continue;
		int check = dev->poll_check();
		if (check == 1) {
			ds->log_event('4',0);
			dev->poll();
			cnt++; // at least one device polled
		} else if (check == 0) {
			ret = std::max(ret, 0);
		}
	}
	/* a reset seen by any register read - the poll above, an uncached
	   read from the file system - not only by the alarm handling: an
	   older owSlave firmware raises no alarm after it */
	resets_handle();
	if (cnt == 0)
		return ret; // no device needs polling
	return cnt;
}

// Global alarm polling, driven by cache.poll rather than any single
// device's poll_interval: the periodic counterpart to GPIO-interrupt-
// driven alarm detection (Ard_i2c::interrupt() -> alarmHandler()), for
// setups without a wired interrupt line, or as a backstop against a
// missed edge even when one is present.
// Returns: -1 disabled (cache.poll <= 0, or SwitchHandler's own
// MODE_ALRAM_POLLING bit is off), 0 not due yet, >=0 number of busses
// that reported an alarm on this pass.
int OwDevices::alarm_poll()
{
	if (cache.poll <= 0)
		return -1;
	if (!(swHdl.mode & MODE_ALRAM_POLLING))
		return -1;
	ds->log_event('5',0);

	auto now = HrClock::now();
	/* compare the durations directly instead of converting to a
	   millisecond count: "cache.poll * 1000" would be computed in 32 bit
	   and only then widened for the comparison, so a large poll interval
	   could overflow it (Coverity OVERFLOW_BEFORE_WIDEN) */
	if (now - last_alarm_poll < std::chrono::seconds(cache.poll))
		return 0;
	last_alarm_poll = now;

	int cnt = 0;
	for (int bus = 0; bus < 4; bus++) {
		if (alarmHandler(bus))
			cnt++;
	}
	return cnt;
}

json OwDevices::alarm_event(uint8_t busNr, const uint8_t adr[8])
{
	// hand the plugins the full device address; the bus number
	// stays in val to match the documented ACT_ALARM_* contract
	string rom = std::format("{:02X}.", adr[0]);
	for (int i = 1; i < 8; i++) {
		// same packing OwDev::rom_code uses, so a plugin can feed
		// this straight into IDevices::get_dev()
		rom += std::format("{:02X}", adr[i]);
	}
	json data = {
		{"bus", busNr},
		{"rom", rom}
	};
	// a ds2408 also hands what raised it: the latches of this
	// alarm (one bit per PIO, gone on the device by now) and the
	// sensed levels read with them
	if (adr[0] == 0x29) {
		auto* dev = dynamic_cast<ds2408*>(find(busNr, adr[1], 0x29));
		if (dev) {
			auto lk = dev->lock();
			data["latch"] = dev->get_last_latch();
			data["sensed"] = dev->data[PIO_LS];
		}
	}
	return data;
}

// Conditional (alarm) search of one bus: every 0x29 device currently
// pulling alarm is handed to SwitchHandler::dev_alarm() in turn.
// Returns true when at least one alarming device was handled.
bool OwDevices::alarmHandler(uint8_t busNr, uint8_t target)
{
#ifdef USE_I2C
	uint8_t adr[8];
	uint8_t j = 0;
	uint8_t cnt = 10;
	bool ret, srch;

	if (ds == nullptr)
		return false;
	{
		// coverity[sleep] - bus mutex must be held for the whole 1-Wire
		// transaction
		std::lock_guard<std::mutex> lock(ds->mtx);

		// coverity[sleep]
		ret = ds->selectChannel(busNr);
		if (!ret)
			// this could be a timeout or other issue
			// must be repeated
			return false;
		if (target != 0xff)
			ds->target_search(target);
		else
			ds->reset_search();
		// improve time by 1 ms with a familiy search for 0x29 only
		// with custom addresses using one byte ID only
		// at the second byte and the remaining according a
		// defined scheme, we could stop even after one byte search
		// coverity[sleep]
		srch = ds->search(adr, false);
	}
	while (srch && cnt > 0) {
		j++;
		try {
			swHdl.dev_alarm(busNr, adr);
		}
		catch (const std::system_error& e) {
			std::cerr << "Caught system error: " << e.what() << '\n';
			std::cerr << "Error code: " << e.code() << '\n';
		}
		json data = alarm_event(busNr, adr);
		plugins.action(ACT_ALARM_AFTER, busNr, &data);
		cnt--;
#ifdef USE_DEBUG
		if (ds->last_err || cnt == 0)
			printf("Error searching = %d\n", ds->last_err);
#endif
		{
			// coverity[sleep] - bus mutex must be held for the whole
			// 1-Wire search step
			std::lock_guard<std::mutex> lock(ds->mtx);
			srch = ds->search(adr, false);
		}
	}

	return j > 0 ? true : false;
#else
	(void)busNr;
	(void)target;
	return false;
#endif
}