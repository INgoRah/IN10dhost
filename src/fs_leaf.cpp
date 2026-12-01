#include <cerrno>
#include <chrono>
#include <cstring>
#include <format>
#include "parse.h"
#include "main.h"
#include "fs_leaf.h"
#include "ow_devices.h"
#include "version.h"

extern OwDevices ow;

// out-of-line definition of the private static members declared in
// fs_leaf.h; this counts as class scope for access control, so it can
// take the address of the private handlers below directly
const FsEntry<FsLeaf> FsLeaf::table[] = {
	{ "settings/log", 1, 0, false, nullptr, nullptr, &FsLeaf::r_log, &FsLeaf::w_log },
	{ "settings/poll", 3, 0, false, nullptr, nullptr, &FsLeaf::r_poll, &FsLeaf::w_poll },
	// before "settings/save": rows match as substrings of the path
	{ "settings/save_interval", 5, 0, false, nullptr, nullptr, &FsLeaf::r_save_interval, &FsLeaf::w_save_interval },
	// write anything: saves the config now
	{ "settings/save", 1, 0, false, nullptr, nullptr, nullptr, &FsLeaf::w_save },
	// write a ROM: drops that device, also from the config
	{ "settings/unplug", 1, 0, false, nullptr, nullptr, nullptr, &FsLeaf::w_unplug },
	// write anything: saves status/1wire.vcd to the log dir now
	{ "settings/vcd_save", 1, 0, false, nullptr, nullptr, nullptr, &FsLeaf::w_1wire_save },
	{ "status/version", 0, 0, false, nullptr, &FsLeaf::version_size, &FsLeaf::r_version, nullptr },
	{ "status/health", 0, 0, false, nullptr, &FsLeaf::health_size, &FsLeaf::r_health, nullptr },
	// the devices not polled, "<rom>" adds, "-<rom>" removes
	{ "status/stale", 0, 0, false, nullptr, &FsLeaf::stale_size, &FsLeaf::r_stale, &FsLeaf::w_stale },
	// TODO query the real size: ow.log_size()
	{ "status/1wire.vcd", 218 + (1024 * 30), 0, false, nullptr, nullptr, &FsLeaf::r_1wire, nullptr },
};
const size_t FsLeaf::n_table = sizeof(FsLeaf::table) / sizeof(FsLeaf::table[0]);

FsLeaf fsLeaf;

// for status/health: when the daemon started
static const auto started = std::chrono::steady_clock::now();

int FsLeaf::r_log(char* buf, size_t, bool, int)
{
	std::sprintf(buf, "%d", (int)logger.get_level());
	return std::strlen(buf);
}

int FsLeaf::w_log(const char* buf, size_t size, int)
{
	try {
		int tmp = parse_num(buf, size);
		if (tmp < 0 || tmp > 8)
			return -EINVAL;
		logger.set_level((LogLevel)tmp);
		return size;
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
}

int FsLeaf::r_poll(char* buf, size_t, bool, int)
{
	std::sprintf(buf, "%d", ow.get_poll());
	return std::strlen(buf);
}

int FsLeaf::w_poll(const char* buf, size_t size, int)
{
	try {
		uint8_t tmp = (uint8_t)(parse_num(buf, size));
		ow.set_poll(tmp);
		return size;
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
}

int FsLeaf::w_save(const char*, size_t size, int)
{
	int r = ow.save();
	return r == 0 ? (int)size : r;
}

int FsLeaf::r_save_interval(char* buf, size_t size, bool, int)
{
	std::snprintf(buf, size, "%d", ow.get_save_interval());
	return std::strlen(buf);
}

/* A ROM as written to a file, in any form OwDev::canonical_rom()
   takes (the CRC byte may be left out), "-" in front sets off. False
   when it is too short for one. */
static bool parse_rom(const char* buf, size_t size, std::string& rom, bool& off)
{
	rom.assign(buf, size);
	while (!rom.empty() && (rom.back() == '\n' || rom.back() == '\r' || rom.back() == '\0'))
		rom.pop_back();
	off = !rom.empty() && rom[0] == '-';
	if (off)
		rom.erase(0, 1);
	return rom.size() >= 14;
}

int FsLeaf::w_unplug(const char* buf, size_t size, int)
{
	std::string rom;
	bool off;

	if (!parse_rom(buf, size, rom, off) || off)
		return -EINVAL;
	int r = ow.unplug(rom);
	return r < 0 ? r : (int)size;
}

/* one ROM per line */
std::string FsLeaf::stale_text() const
{
	std::string s;

	for (int bus = 0; bus < ow.bus_count(); bus++)
		for (const OwDev* dev : ow.list_devices(bus))
			if (dev->stale)
				s += dev->rom + "\n";
	return s;
}

int FsLeaf::r_stale(char* buf, size_t size, bool, int)
{
	std::snprintf(buf, size, "%s", stale_text().c_str());
	return std::strlen(buf);
}

int FsLeaf::stale_size(int) const
{
	return (int)stale_text().size();
}

int FsLeaf::w_stale(const char* buf, size_t size, int)
{
	std::string rom;
	bool off;

	if (!parse_rom(buf, size, rom, off))
		return -EINVAL;
	int r = ow.set_stale(rom, !off);
	return r < 0 ? r : (int)size;
}

// seconds, 0 switches the timer off, at most a day
int FsLeaf::w_save_interval(const char* buf, size_t size, int)
{
	std::string s(buf, size);
	size_t end = 0;
	long v;

	try {
		v = std::stol(s, &end);
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
	while (end < s.size() && (s[end] == '\n' || s[end] == '\r' || s[end] == '\0'))
		end++;
	if (end != s.size() || v < 0 || v > 24 * 3600)
		return -EINVAL;
	ow.set_save_interval((int)v);
	return size;
}

int FsLeaf::r_1wire(char* buf, size_t size, bool, int)
{
	return ow.log_dump(buf, size);
}

int FsLeaf::w_1wire_save(const char*, size_t size, int)
{
	if (ow.log_save().empty())
		return -EIO;
	return size;
}

int FsLeaf::r_version(char* buf, size_t size, bool, int)
{
	std::snprintf(buf, size, "%s\n", version_string());
	return std::strlen(buf);
}

int FsLeaf::version_size(int) const
{
	return (int)std::strlen(version_string()) + 1;
}

/* "2026-10-09 08:12:03" in the local time zone, like the journal */
static std::string local_time(std::chrono::system_clock::time_point tp)
{
	auto t = std::chrono::floor<std::chrono::seconds>(tp);
	try {
		return std::format("{:%F %T}", std::chrono::zoned_time{std::chrono::current_zone(), t});
	} catch (const std::exception&) {
		// no time zone data: UTC, marked as such
		return std::format("{:%F %T} UTC", t);
	}
}

/* "<last time> <message>", "-" while there was none */
static std::string recent_line(const Logger::Recent& r)
{
	if (r.count == 0)
		return "-";
	return local_time(r.when) + " " + r.last;
}

/* uptime in seconds, warning and error counts since the start, the
   last of each:

   uptime 86400
   warnings 3
   errors 0
   last_warning 2026-10-09 08:12:03 29.0701F8FE6677F4: DS2450 read result CRC mismatch
   last_error -
   last_save 2026-10-09 08:00:00
*/
std::string FsLeaf::health_text() const
{
	auto up = std::chrono::duration_cast<std::chrono::seconds>(
		std::chrono::steady_clock::now() - started).count();
	Logger::Recent w = logger.warnings();
	Logger::Recent e = logger.errors();
	auto saved = ow.last_saved();
	std::string last_save = saved.time_since_epoch().count() == 0 ? std::string("-")
		: local_time(saved);

	return std::format("uptime {}\nwarnings {}\nerrors {}\nlast_warning {}\nlast_error {}\nlast_save {}\n",
		up, w.count, e.count, recent_line(w), recent_line(e), last_save);
}

int FsLeaf::r_health(char* buf, size_t size, bool, int)
{
	std::snprintf(buf, size, "%s", health_text().c_str());
	return std::strlen(buf);
}

int FsLeaf::health_size(int) const
{
	return (int)health_text().size();
}

std::vector<std::string> FsLeaf::dir(const std::string& path) const
{
	return fs_table::dir(*this, table, n_table, path);
}

int FsLeaf::attr(const std::string& path) const
{
	return fs_table::attr(*this, table, n_table, path);
}

int FsLeaf::open(const std::string& path) const
{
	return fs_table::open(table, n_table, path);
}

int FsLeaf::read(const std::string& path, char* buf, size_t size, bool uncached)
{
	return fs_table::read(*this, table, n_table, path, buf, size, uncached);
}

int FsLeaf::write(const std::string& path, const char* buf, size_t size)
{
	return fs_table::write(*this, table, n_table, path, buf, size);
}
