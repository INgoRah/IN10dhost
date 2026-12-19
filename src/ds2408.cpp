#include <bit>
#include <fstream>
#include <iostream>
#include <algorithm>
#include <cctype>
#include <sstream>
#include <string>
#include <fuse3/fuse.h>
#include "parse.h"
#include "main.h"
#include "fs.h"
#include "ow_devices.h"
#include "ard_i2c.h"
#include "ds2408.h"
#include "plugins.h"
#include "fw_update.h"

#define LATCH_RESET_RETRY 20
/* between the tries of a latch reset or PIO write: short, the bus lock
   is held meanwhile */
#define RETRY_WAIT_US 200
/** Retries for activity latch reset */
#define ACTRES_RETRY 5;
/** Retries for register read */
#define REG_RETRY 20
#define PIOSET_RETRY 20

extern Plugins plugins;

// out-of-line definition of the private static members declared in
// ds2408.h; this counts as class scope for access control, so it can
// take the address of the private handlers below directly
// PIO.*, sensed.* and latch.* are aggregates: besides .0 .. .7 also
// .ALL (idx 8) and .BYTE (idx 9), as in owfs. Matching is by substring
// and the first hit wins, so they have to come before the plain "BYTE".
const FsEntry<ds2408> ds2408::table[] = {
	{ "PIO.*", 3, 8, false, &ds2408::vis_pio, nullptr, &ds2408::r_pio, &ds2408::w_pio, AGG_ALL_BYTE },
	{ "sensed.*", 2, 8, false, &ds2408::vis_sensed, nullptr, &ds2408::r_sensed, nullptr, AGG_ALL_BYTE },
	{ "latch.*", 2, 8, false, &ds2408::vis_latched, nullptr, &ds2408::r_latched, &ds2408::w_latched, AGG_ALL_BYTE },
	{ "BYTE", 3, 0, false, nullptr, nullptr, &ds2408::r_byte, &ds2408::w_byte },
	{ "cfg", 3 * DS2408_CFG_SIZE, 0, false, nullptr, nullptr, &ds2408::r_cfg, &ds2408::w_cfg },
	{ "pin.*/name", PIN_NAME_MAX, 8, false, nullptr, nullptr, &ds2408::r_pin_name, &ds2408::w_pin_name },
	{ "pin.*/func", 20, 8, false, nullptr, nullptr, &ds2408::r_pin_func, &ds2408::w_pin_func },
	{ "pin.*/role", 10, 8, false, nullptr, nullptr, &ds2408::r_pin_role, &ds2408::w_pin_role },
	{ "pin.*/room", PIN_NAME_MAX, 8, false, nullptr, nullptr, &ds2408::r_pin_room, &ds2408::w_pin_room },
	{ "threshold", 3, 0, false, nullptr, nullptr, &ds2408::r_threshold, &ds2408::w_threshold },
	{ "brightness", 3, 0, false, nullptr, nullptr, &ds2408::r_brightness, &ds2408::w_brightness },
	{ "extport", 9, 0, false, &ds2408::vis_extport, nullptr, &ds2408::r_extport, &ds2408::w_extport },
	{ "level.*", 3, 8, false, &ds2408::vis_level, nullptr, &ds2408::r_level, &ds2408::w_level },
	{ "watchdog", 5, 0, false, nullptr, nullptr, &ds2408::r_watchdog, nullptr },
	{ "crc_errors", 5, 0, false, nullptr, nullptr, &ds2408::r_crc_errors, nullptr },
	// write an image file name: firmware update; read: how it goes
	{ "firmware", 0, 0, false, &ds2408::vis_firmware, &ds2408::firmware_size, &ds2408::r_firmware, &ds2408::w_firmware },
};
const size_t ds2408::n_table = sizeof(ds2408::table) / sizeof(ds2408::table[0]);

// A pin as saved with the device config; its level is not kept, see Pin
void to_json(json& j, const Pin& p)
{
	j = json{
		{ "name", p.name },
		{ "role", pin_role_str(p.role) },
		{ "room", p.room },
	};
}

// missing fields and an unknown role (a hand edited config) fall back
// to the defaults; level is left as it is. A room of an older config
// is made a room name (see room_parse()): lower case, a space is '_';
// one with any other character is dropped.
void from_json(const json& j, Pin& p)
{
	p.name = j.value("name", "");
	p.role = pin_role_parse(j.value("role", "")).value_or(PinRole::none);
	std::string room = j.value("room", "");
	std::replace(room.begin(), room.end(), ' ', '_');
	auto r = room_parse(room);
	if (!r)
		logger.warn(std::format("room \"{}\" dropped: only letters, digits, - and _", room));
	p.room = r.value_or("");
}

ds2408::~ds2408()
{
	if (fw_thread.joinable())
		fw_thread.join();
}

json ds2408::to_json() const {
	auto lk = lock();
	json j = OwDev::to_json(); // Get base class fields
	// Add ds2408 specific fields
	j["cfg"] = cfg;
	j["threshold"] = threshold;
	j["brightness"] = brightness;
	j["pins"] = pins;
	if (roles_auto)
		j["roles_auto"] = true;

	return j;
};

/* Once per device: a pin with func BTN and no role gets the role button.
   Only with a known config (not all 0 or ff, as before the first read);
   called with the device lock held. */
void ds2408::auto_roles()
{
	if (roles_auto)
		return;
	bool known = false;
	for (int i = 0; i < 8; i++) {
		uint8_t f = cfg[CFG_PIN_ID + i];
		if (f != 0 && f != 0xff)
			known = true;
	}
	if (!known)
		return;
	for (int i = 0; i < 8; i++) {
		if (cfg[CFG_PIN_ID + i] == 0x10 && pins[i].role == PinRole::none) {
			pins[i].role = PinRole::button;
			logger.info(std::format("{}: pin.{} is a button (func BTN), role set", display_name(), i));
		}
	}
	roles_auto = true;
}

void ds2408::from_json(const json& j) {
	auto lk = lock();
	OwDev::from_json(j); // Delegate common fields to base
	if (j.contains("cfg")) {
		j.at("cfg").get_to(cfg);
	}
	if (j.contains("threshold")) {
		j.at("threshold").get_to(threshold);
	}
	if (j.contains("brightness")) {
		j.at("brightness").get_to(brightness);
	}
	// tolerate a shorter list, the remaining pins keep their default
	if (j.contains("pins")) {
		const json& jp = j.at("pins");
		for (size_t i = 0; i < jp.size() && i < pins.size(); i++)
			jp.at(i).get_to(pins[i]);
	} else if (j.contains("pin_names")) {
		// older configs only stored the names
		const json& names = j.at("pin_names");
		for (size_t i = 0; i < names.size() && i < pins.size(); i++)
			names.at(i).get_to(pins[i].name);
	}
	roles_auto = j.value("roles_auto", false);
	auto_roles();
}

// --- fs_table.h handlers -----------------------------------------------
// The fs_table.h handlers below are only called from fs_read()/
// fs_write()/fs_dir(), which already hold the device lock. They take it
// again (it is recursive) because static analysis cannot follow the call
// through the table's member pointers and would see unguarded access.

int ds2408::r_byte(char* buf, size_t, bool uncached, int)
{
	auto lk = lock();
	if (uncached)
		reg_read(false);
	std::sprintf(buf, "%d", data[PIO_OUT]);
	return std::strlen(buf);
}

int ds2408::w_byte(const char* buf, size_t size, int)
{
	auto lk = lock();
	try {
		uint8_t tmp = (uint8_t)(parse_num(buf, size) & 0xff);
		pio_set(tmp);
		return size;
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
}

// the aggregate instances of PIO.*, sensed.* and latch.*, see table
enum { IDX_ALL = 8, IDX_BYTE = 9 };

// "b0,b1,...,b7" as owfs writes a bitfield's .ALL
static int fmt_all(char* buf, uint8_t bits)
{
	char* p = buf;
	for (int i = 0; i < 8; i++)
		p += std::sprintf(p, i ? ",%d" : "%d", (bits >> i) & 1);
	return p - buf;
}

// a written value without a C string's NUL or the newline of a shell
// redirect
static std::string trimmed(const char* buf, size_t size)
{
	std::string s(buf, size);

	s = s.substr(0, s.find('\0'));
	while (!s.empty() && std::isspace((unsigned char)s.back()))
		s.pop_back();
	return s;
}

// .ALL as fmt_all() writes it: exactly eight comma separated 0 or 1
static bool parse_all(const std::string& s, uint8_t& bits)
{
	std::stringstream ss(s);
	std::string item;
	int i = 0;

	bits = 0;
	while (std::getline(ss, item, ',')) {
		while (!item.empty() && std::isspace((unsigned char)item.front()))
			item.erase(0, 1);
		while (!item.empty() && std::isspace((unsigned char)item.back()))
			item.pop_back();
		if (i > 7 || (item != "0" && item != "1"))
			return false;
		if (item == "1")
			bits |= 1 << i;
		i++;
	}
	return i == 8;
}

// .BYTE: a number 0..255, see parse_num()
static bool parse_byte(const std::string& s, uint8_t& bits)
{
	try {
		int v = parse_num(s.data(), s.size());
		if (v < 0 || v > 255)
			return false;
		bits = (uint8_t)v;
		return true;
	} catch (const std::invalid_argument&) {
		return false;
	} catch (const std::out_of_range&) {
		return false;
	}
}

// one bit, .ALL or .BYTE of bits, depending on idx
static int fmt_bits(char* buf, int idx, uint8_t bits)
{
	if (idx == IDX_ALL)
		return fmt_all(buf, bits);
	if (idx == IDX_BYTE)
		return std::sprintf(buf, "%d", bits);
	return std::sprintf(buf, "%d", (bits >> idx) & 1);
}

uint8_t ds2408::pio_mask() const
{
	auto lk = lock();
	uint8_t bits = 0;

	for (uint8_t i = 0; i < 8; i++)
		if (pin_is_on(i))
			bits |= 1 << i;
	return bits;
}

void ds2408::pio_mask_set(uint8_t on)
{
	auto lk = lock();
	uint8_t tmp = data[PIO_OUT];

	for (uint8_t i = 0; i < 8; i++) {
		bool want = on & (1 << i);
		if (cfg[CFG_PIN_ID + i] == CFG_OUT_PWM) {
			if (want != pin_is_on(i))
				pin_switch(i, want ? ON : OFF);
		} else if (want) {
			// active low, see pin_switch()
			tmp &= ~(1 << i);
		} else {
			tmp |= 1 << i;
		}
	}
	// all plain outputs in one write
	pio_set(tmp);
}

// uncached: the registers are read first, as for BYTE; a PWM level is
// only known here, the device does not report it
int ds2408::r_pio(char* buf, size_t, bool uncached, int idx)
{
	auto lk = lock();
	if (uncached)
		reg_read(false);
	if (idx >= IDX_ALL)
		return fmt_bits(buf, idx, pio_mask());
	if (cfg[CFG_PIN_ID + idx] == CFG_OUT_PWM)
		std::sprintf(buf, "%d", pins[idx].level);
	else
		// inverted: 1 = OFF (output latch bit 0), 0 = ON (latch bit 1)
		std::sprintf(buf, "%d", (data[PIO_OUT] & (0x1 << idx)) ? 0 : 1);
	return std::strlen(buf);
}

int ds2408::w_pio(const char* buf, size_t size, int idx)
{
	auto lk = lock();
	if (idx >= IDX_ALL) {
		uint8_t bits;
		std::string s = trimmed(buf, size);

		if (!(idx == IDX_ALL ? parse_all(s, bits) : parse_byte(s, bits)))
			return -EINVAL;
		pio_mask_set(bits);
		return size;
	}
	try {
		uint8_t tmp = (uint8_t)(parse_num(buf, size) & 0xff);
		logger.debug(std::format("{}.{}: set PIO.{} = {}", name, pins[idx].name, idx, tmp));
		// inverted for plain IO: writing 1 clears the output latch bit,
		// writing 0 sets it (see pin_switch); PWM takes the level as is
		pin_switch(idx, (tmp == 0 ? OFF : ON), tmp);
		return size;
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
}

int ds2408::r_sensed(char* buf, size_t, bool uncached, int idx)
{
	auto lk = lock();
	if (uncached)
		reg_read(false);
	/* sensed from register 0x88 */
	return fmt_bits(buf, idx, data[PIO_LS]);
}

int ds2408::r_latched(char* buf, size_t, bool, int idx)
{
	auto lk = lock();
	/* activity latch as collected by the alarm handling, alarm_read() */
	return fmt_bits(buf, idx, latched);
}

// Writing anything to latch.N, latch.ALL or latch.BYTE clears all
// latches of the device and its alarm flag, which also drops it from
// /alarm - the value is ignored, as in owfs. Nothing else clears them.
int ds2408::w_latched(const char*, size_t size, int)
{
	auto lk = lock();
	if (data[PIO_LATCH] != 0) {
		logger.verbose(rom + " latch reset: cleared from the file system");
		// coverity[sleep] - bus mutex must be held for the whole 1-Wire
		// transaction; see latch_reset()
		std::lock_guard<std::mutex> lock(ds->mtx);
		latch_reset();
	}
	data[PIO_LATCH] = 0;
	latched = 0;
	alarm = false;
	return size;
}

int ds2408::r_cfg(char* buf, size_t size, bool uncached, int)
{
	auto lk = lock();
	if (uncached)
		// coverity[sleep] - bus mutex must be held
		if (cfg_read() == -1)
			return -EAGAIN;
	//   |CRC |  RES    |SW   1    2    3    4    5    6    7   | CFG  1    2    3    4    5    6    7  |FEA |OFF |MAJ |MIN |TYP |   OFF   |   FACT  |S   |IO  |TH  |TL  |TYP |THR |DIMD|DIMU|DIF |TM1 |TM2 |SWA0|SWA1|SWA2|SWA3|SWA4|SWA5|SWA6.
	for (int i = 0; i < DS2408_CFG_SIZE && (size_t)((i + 1) * 3) < size - 1; i++) {
		std::sprintf(buf + i * 3, "%02X ", cfg[i]);
	}
	return std::strlen(buf);
}

// Takes hex bytes without 0x separated by white space, e.g. "10 21 23",
// and writes them to the device starting at cfg[0] - the same layout
// r_cfg() prints, so its output can be written back as is
int ds2408::w_cfg(const char* buf, size_t size, int)
{
	auto lk = lock();
	uint8_t tmp[DS2408_CFG_SIZE];
	int len = 0;
	std::istringstream in(std::string(buf, size));
	std::string tok;

	while (in >> tok) {
		if (len == DS2408_CFG_SIZE || tok.size() > 2
				|| !std::all_of(tok.begin(), tok.end(), ::isxdigit))
			return -EINVAL;
		tmp[len++] = (uint8_t)std::stoul(tok, nullptr, 16);
	}
	if (len == 0)
		return -EINVAL;

	// coverity[sleep] - bus mutex must be held
	if (cfg_write(tmp, len) != len)
		return -EAGAIN;
	return size;
}

// drops the newline a shell redirect adds, or a C string's NUL
static std::string pin_input(const char* buf, size_t size)
{
	std::string s(buf, size);

	while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == '\0'))
		s.pop_back();
	return s;
}

int ds2408::r_pin_name(char* buf, size_t size, bool, int idx)
{
	auto lk = lock();
	std::snprintf(buf, size, "%s", pin_label(idx).c_str());
	return std::strlen(buf);
}

std::string ds2408::pin_label(int pio) const
{
	auto lk = lock();
	if (pio < 0 || pio > 7)
		return std::string("?");
	if (!pins[pio].name.empty())
		return pins[pio].name;
	// as its file: PIO.N for an output, sensed.N for an input; PIO.N
	// while the pin's func is not known
	uint8_t f = cfg[CFG_PIN_ID + pio];
	if (f != 0 && f != 0xff && !pin_is_output(pio))
		return std::format("sensed.{}", pio);
	return std::format("PIO.{}", pio);
}

// Handled here rather than by the base class, whose fs_write() matches
// "name" as a substring and would rename the device itself. An empty
// name resets the pin to its default.
int ds2408::w_pin_name(const char* buf, size_t size, int idx)
{
	auto lk = lock();
	std::string s = pin_input(buf, size);

	if (s.size() > PIN_NAME_MAX)
		return -EINVAL;
	pins[idx].name = std::move(s);
	return size;
}

PinRole ds2408::role(int pio) const
{
	auto lk = lock();
	if (pio < 0 || pio > 7)
		return PinRole::none;
	return pins[pio].role;
}

std::string ds2408::room(int pio) const
{
	auto lk = lock();
	if (pio < 0 || pio > 7)
		return std::string();
	return pin_room(pio);
}

PinInfo ds2408::pin_info(int i) const
{
	auto lk = lock();
	PinInfo info;

	static_cast<Pin&>(info) = pins[i];
	info.room = pin_room(i);
	info.name = pin_label(i);
	info.rom = rom;
	info.pin = i;
	info.output = pin_is_output(i);
	info.pwm = cfg[CFG_PIN_ID + i] == CFG_OUT_PWM;
	info.on = info.output ? pin_is_on(i) : (data[PIO_LS] & (1 << i)) != 0;
	return info;
}

void ds2408::pins_get(std::vector<PinInfo>& out, PinRole r) const
{
	auto lk = lock();
	for (int i = 0; i < 8; i++) {
		if (pins[i].role == PinRole::none || (r != PinRole::none && pins[i].role != r))
			continue;
		out.push_back(pin_info(i));
	}
}

void ds2408::room_pins_get(std::vector<PinInfo>& out, const std::string& room) const
{
	auto lk = lock();
	for (int i = 0; i < 8; i++) {
		// the device's room only counts for a pin in use (with a role)
		const std::string& r = pins[i].room.empty() && pins[i].role != PinRole::none
			? OwDev::room : pins[i].room;
		if (r.empty() || (!room.empty() && r != room))
			continue;
		out.push_back(pin_info(i));
	}
}

// PWM pins one by one, the plain outputs together with a single pio_set()
int ds2408::role_switch(PinRole r, bool on)
{
	auto lk = lock();
	uint8_t set = 0, clr = 0;
	int failed = 0;

	if (r == PinRole::none)
		return 0;
	for (int i = 0; i < 8; i++) {
		if (pins[i].role != r || !pin_is_output(i) || pin_is_on(i) == on)
			continue;
		if (cfg[CFG_PIN_ID + i] == CFG_OUT_PWM) {
			if (pin_switch(i, on ? ON : OFF) != 0)
				failed++;
		} else if (on) {
			// active low, see pin_switch()
			clr |= 1 << i;
		} else {
			set |= 1 << i;
		}
	}
	if (set | clr) {
		uint8_t pio = (data[PIO_OUT] | set) & ~clr;
		if (pio_set(pio) != 0xAA)
			failed += std::popcount((uint8_t)(set | clr));
	}
	return failed;
}

int ds2408::r_pin_role(char* buf, size_t size, bool, int idx)
{
	auto lk = lock();
	std::snprintf(buf, size, "%s", pin_role_str(pins[idx].role));
	return std::strlen(buf);
}

// one of the names in interface/pin.h, case-insensitive; an empty write
// resets it to "none"
int ds2408::w_pin_role(const char* buf, size_t size, int idx)
{
	auto lk = lock();
	auto r = pin_role_parse(pin_input(buf, size));

	if (!r)
		return -EINVAL;
	pins[idx].role = *r;
	return size;
}

int ds2408::r_pin_room(char* buf, size_t size, bool, int idx)
{
	auto lk = lock();
	std::snprintf(buf, size, "%s", pins[idx].room.c_str());
	return std::strlen(buf);
}

// a room name, see room_parse(): kept in lower case; an empty write
// clears it
int ds2408::w_pin_room(const char* buf, size_t size, int idx)
{
	auto lk = lock();
	auto r = room_parse(pin_input(buf, size));

	if (!r || r->size() > PIN_NAME_MAX)
		return -EINVAL;
	pins[idx].room = std::move(*r);
	return size;
}

int ds2408::r_pin_func(char* buf, size_t, bool, int idx)
{
	auto lk = lock();
	switch(cfg[CFG_PIN_ID + idx]) {
		case 0x21:
			std::sprintf(buf, "OUT");
			break;
		case 0x23:
			std::sprintf(buf, "PWM");
			break;
		case 0x10:
			std::sprintf(buf, "BTN");
			break;
		case 0x11:
			std::sprintf(buf, "SW");
			break;
		case 0x05:
			std::sprintf(buf, "PASS");
			break;
		case 0x06:
			std::sprintf(buf, "INV");
			break;
		case 0x07:
			std::sprintf(buf, "INV_PU");
			break;
		case 0x02:
			std::sprintf(buf, "ACT_HIGH");
			break;
		default:
			std::sprintf(buf, "%X", cfg[CFG_PIN_ID + idx]);
			break;
	}
	return std::strlen(buf);
}

int ds2408::w_pin_func(const char* buf, size_t size, int idx)
{
	auto lk = lock();
	try {
		uint8_t tmp = (uint8_t)(parse_num(buf, size) & 0xff);
		cfg[CFG_PIN_ID + idx] = tmp;
		return size;
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
}

int ds2408::r_threshold(char* buf, size_t, bool, int)
{
	auto lk = lock();
	std::sprintf(buf, "%d", threshold);
	return std::strlen(buf);
}

int ds2408::w_threshold(const char* buf, size_t size, int)
{
	auto lk = lock();
	try {
		uint8_t tmp = (uint8_t)(parse_num(buf, size) & 0xff);
		if (threshold_set(tmp) == 0)
			return size;
		return -EAGAIN;
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
}

int ds2408::r_brightness(char* buf, size_t, bool, int)
{
	auto lk = lock();
	std::sprintf(buf, "%d", brightness);
	return std::strlen(buf);
}

int ds2408::w_brightness(const char* buf, size_t size, int)
{
	auto lk = lock();
	try {
		uint8_t tmp = (uint8_t)(parse_num(buf, size) & 0xff);
		if (brightness_set(tmp) == 0)
			return size;
		return -EAGAIN;
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
}

bool ds2408::has_feature(uint16_t min_ver, uint8_t feat) const
{
	auto lk = lock();
	uint16_t ver = (uint16_t)(cfg[CFG_VERS_ID] << 8 | cfg[CFG_VERS_ID + 1]);

	return ver >= min_ver && (cfg[CFG_FEAT_ID] & feat) == 0;
}

bool ds2408::vis_extport(int) const
{
	return has_feature(FEAT_EXTPORT_MIN_VERSION, FEAT_TIMER);
}

// experimental extended port: "<ddr> <port>", decimal or 0x hex, as
// DDRC and PORTC of the owSlave
int ds2408::r_extport(char* buf, size_t, bool, int)
{
	auto lk = lock();
	// readable only where it is listed, see vis_extport()
	if (!vis_extport(0))
		return -ENOENT;
	std::sprintf(buf, "0x%02x 0x%02x", ext_ddr, ext_port);
	return std::strlen(buf);
}

int ds2408::w_extport(const char* buf, size_t size, int)
{
	auto lk = lock();
	std::istringstream in(std::string(buf, size));
	std::string tok[2], extra;
	int val[2];

	if (!vis_extport(0))
		return -ENOENT;
	if (!(in >> tok[0] >> tok[1]) || in >> extra)
		return -EINVAL;
	try {
		for (int i = 0; i < 2; i++) {
			val[i] = parse_num(tok[i].data(), tok[i].size());
			if (val[i] < 0 || val[i] > 0xff)
				return -EINVAL;
		}
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
	uint8_t ddr = (uint8_t)val[0], port = (uint8_t)val[1];
	if (extport_set(ddr, port) != 0)
		return -EAGAIN;
	return size;
}

// watchdog resets seen since the start
int ds2408::r_watchdog(char* buf, size_t, bool, int)
{
	auto lk = lock();
	std::sprintf(buf, "%u", wdt_count);
	return std::strlen(buf);
}

// register reads dropped for a CRC mismatch since the start
int ds2408::r_crc_errors(char* buf, size_t, bool, int)
{
	auto lk = lock();
	std::sprintf(buf, "%u", crc_errors);
	return std::strlen(buf);
}

bool ds2408::vis_pio(int idx) const
{
	auto lk = lock();
	// .ALL and .BYTE are always there, as in owfs
	if (idx >= IDX_ALL)
		return true;
	return pin_is_output(idx);
}

bool ds2408::pin_is_output(int pio) const
{
	auto lk = lock();
	if (pio < 0 || pio > 7)
		return false;
	switch (cfg[CFG_PIN_ID + pio]) {
		case 0xff:
		case 0:
			return false;
		default:
			return (cfg[CFG_PIN_ID + pio] & CFG_OUT_MASK) != 0;
	}
}

bool ds2408::vis_level(int idx) const
{
	auto lk = lock();
	return cfg[CFG_PIN_ID + idx] == CFG_OUT_PWM;
}

// level.* is the PWM level in percent, 0 = off .. 100 = full on, handed
// to level_set() as is.
int ds2408::r_level(char* buf, size_t, bool, int idx)
{
	auto lk = lock();
	// readable only where it is listed, see vis_level()
	if (!vis_level(idx))
		return -ENOENT;
	std::sprintf(buf, "%d", pins[idx].level);
	return std::strlen(buf);
}

int ds2408::w_level(const char* buf, size_t size, int idx)
{
	auto lk = lock();
	int pct;

	if (!vis_level(idx))
		return -ENOENT;
	try {
		pct = parse_num(buf, size);
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
	if (pct < 0 || pct > 100)
		return -EINVAL;

	if (level_set((uint8_t)idx, (uint8_t)pct) != 0xAA)
		return -EAGAIN;

	return size;
}

bool ds2408::vis_sensed(int idx) const
{
	auto lk = lock();
	// .ALL and .BYTE are always there, as in owfs
	if (idx >= IDX_ALL)
		return true;
	switch (cfg[CFG_PIN_ID + idx]) {
		case 0xff:
		case 0:
			return false;
		default:
			return (vis_pio(idx)) == 0;
	}
}

bool ds2408::vis_latched(int idx) const
{
	auto lk = lock();
	// .ALL and .BYTE are always there, as in owfs
	if (idx >= IDX_ALL)
		return true;
	switch (cfg[CFG_PIN_ID + idx]) {
		case 0xff:
		case 0:
			return false;
		default:
			return true;
	}
}

// --- IFs, all table-driven ----------------------------------------------

std::vector<std::string> ds2408::fs_dir(string& path) const
{
	auto lk = lock();
	if (fs_table::in_instance_dir(table, n_table, path))
		return fs_table::dir(*this, table, n_table, path);

	std::vector<std::string> dir = OwDev::fs_dir(path);
	std::vector<std::string> extra = fs_table::dir(*this, table, n_table, path);
	dir.insert(dir.end(), extra.begin(), extra.end());
	return dir;
}

int ds2408::fs_attr(std::string& path) const
{
	auto lk = lock();
	int r = fs_table::attr(*this, table, n_table, path);
	if (r != fs_table::NOT_FOUND)
		return r;
	return OwDev::fs_attr(path);
}

int ds2408::fs_read(string& path, char* buf, size_t size, bool uncached)
{
	auto lk = lock();
	if (fw_busy && path.find("firmware") == string::npos)
		return -EBUSY;
	int r = fs_table::read(*this, table, n_table, path, buf, size, uncached);
	if (r != fs_table::NOT_FOUND) {
		return r;
	}
	return OwDev::fs_read(path, buf, size, uncached);
}

int ds2408::fs_write(string& path, const char* buf, size_t size)
{
	auto lk = lock();
	if (fw_busy && path.find("firmware") == string::npos)
		return -EBUSY;
	int r = fs_table::write(*this, table, n_table, path, buf, size);
	if (r != fs_table::NOT_FOUND)
		return r;
	return OwDev::fs_write(path, buf, size);
}

void ds2408::begin(bool soft)
{
	auto lk = lock();
	if (soft)
		return;
	// if not soft read regs, cfg ...
	//cfg_read();
	reg_read(true);
	// level_set
}

/* Only ever called once poll_check() has just returned 1: reads the
   registers, the latches stay for the alarm handling. For firmware that
   raises no alarm after a reset, OwDevices::dev_poll() reports one
   found here. */
int ds2408::poll()
{
	auto lk = lock();
	return reg_read(false) == 0xAA ? 1 : 0;
}

uint8_t ds2408::latch_reset()
{
	auto lk = lock();
	if (fw_busy)
		return 0xff;
	uint8_t retry, tmp;
	bool res;
#ifdef USE_I2C
	uint8_t err = 0;
#endif
	retry = LATCH_RESET_RETRY - 1;
	do {
		tmp = 0xff;
		// select this device's bus first: called on its own (w_latched)
		// the controller may still be on whichever bus was used last,
		// and the reset would go to a device on the wrong bus
		res = ds->selectChannel(bus) && ds->reset();
		if (res && ds->last_err == 0)
			// coverity[sleep] - bus mutex must be held
			ds->select(addr);
		if (ds->last_err == 0)
			ds->write (0xC3);
		if (ds->last_err == 0)
			tmp = ds->read();
#ifndef USE_I2C
		// simulated bus: behave like a successful reset
		data[PIO_LATCH] = 0;
		return 0xaa;
#else
		// data[PIO_LATCH] mirrors the device: cleared once its latch
		// is. Whoever needs the latches takes a copy first, see
		// reg_read() (last_latch) and alarm_read().
		if (tmp == 0xAA) {
			data[PIO_LATCH] = 0;
			break;
		}
		if (ds->last_err != 0) {
			err = ds->last_err;
		}
		if (err == 0)
			err = ds->last_err;
		// coverity[sleep] - bus mutex must be held
		usleep(RETRY_WAIT_US);
#endif
	} while (--retry > 0);

	if (retry == 0)
		return 0xff;

	return tmp;
}

bool ds2408::pin_is_on(uint8_t pio) const
{
	auto lk = lock();
	if (pio > 7)
		return false;
	if (cfg[CFG_PIN_ID + pio] == CFG_OUT_PWM)
		return pins[pio].level > 0;
	return (data[PIO_OUT] & (1 << pio)) == 0;
}

uint8_t ds2408::pin_switch(uint8_t pio, enum _pio_mode state, uint8_t lvl)
{
	auto lk = lock();
	//logger.log(LogLevel::DEBUG, "PIO cfg=" + std::to_string(cfg[CFG_PIN_ID + pio]));
	// check whether this is a level or simple IO
	if (cfg[CFG_PIN_ID + pio] == CFG_OUT_PWM) {
		if (state == TOGGLE ) {
			if (pins[pio].level == 0)
				lvl = 100;
			else
				lvl = 0;
		} else if (state == OFF) {
			lvl = 0;
		} else if (state == ON && lvl == 0) {
			// ON without a level, e.g. from the switch handler: full on
			lvl = 100;
		}
		// TODO Toggle leads to dim stages
		// level_set() keeps the level for readback once it is applied
		if (level_set(pio, lvl) != 0xAA)
			return -1;
	} else {
		uint8_t tmp = 0;

		// TODO guard data struct
		if (state == TOGGLE) {
			if (data[PIO_OUT] & (0x1 << pio))
				tmp = data[PIO_OUT] & ~(0x01 << pio);
			else
				tmp = data[PIO_OUT] | (0x01 << pio);
		} else {
			// active low: ON clears the latch bit, OFF sets it
			if (state == ON)
				tmp = data[PIO_OUT] & ~(0x01 << pio);
			if (state == OFF)
				tmp = data[PIO_OUT] | (0x01 << pio);
		}
		pio_set(tmp);
	}
	return 0;
}

/* The PWM pins' bits: always written as 1 (off), the level commands
   drive them. While its PWM runs the timer has the pin, a 1 does not
   change it. A 0 makes it a plain output driven low - the PWM gone - and
   the device then takes it as on without a timer and ignores any level
   (owSlave timed_switch(): "already on"), until a TMR_TYPE_STOP. The
   level is in pins[].level, not in this bit, see pin_is_on(). */
uint8_t ds2408::pwm_mask() const
{
	auto lk = lock();
	uint8_t m = 0;

	for (uint8_t i = 0; i < 8; i++)
		if (cfg[CFG_PIN_ID + i] == CFG_OUT_PWM)
			m |= 1 << i;
	return m;
}

uint8_t ds2408::pio_set(uint8_t pio)
{
	auto lk = lock();
	if (fw_busy)
		return 0xff;
	uint8_t r, retry, err = 0;
	bool ret;

	pio |= pwm_mask();
	logger.debug(std::format("Set {} {} PIO {:#x}", rom, name, pio));

	{
	// coverity[sleep] - bus mutex must be held for the whole 1-Wire
	// transaction (reset/select/write/read + retries)
	std::lock_guard<std::mutex> lock(ds->mtx);
		retry = PIOSET_RETRY - 1;
		do {
			ret = ds->selectChannel(bus);
			if (ret)
				ret = ds->reset();
			if (ret)
				// coverity[sleep] - bus mutex must be held
				ds->select(addr);
			if (ds->last_err == 0)
				ds->write (0x5A);
			if (ds->last_err == 0)
				ds->write (pio);
			if (ds->last_err == 0)
				ds->write (0xFF & ~(pio));
			//if (ds->last_err == 0)
			// lets try a pseudo read at least to avoid
			// a hung dev
			r = ds->read();
#ifndef USE_I2C
#ifdef TESTING
			r = sim_fail ? 0xff : 0xAA;
#else
			r = 0xAA;
#endif
#endif
			if (r == 0xAA) {
				break;
			}
			if (err == 0)
				err = ds->last_err;
			// coverity[sleep] - bus mutex must be held
			usleep(RETRY_WAIT_US);
		} while (--retry > 0);
		// if err && retry > 0: err = 0
		if (r == 0xAA) {
			// success
			latch_reset();
		}
	}
	if (r == 0xAA)
		out_known = true;
	if (r == 0xAA && data[PIO_OUT] != pio) {
		uint8_t diff = data[PIO_OUT] ^ pio;

		data[PIO_OUT] = pio;
		out_changed(diff, false);
	}
	return r;
}

/* The "output" event line of one pin, and its entry for the "changed"
   list of ACT_DEV_CHANGE; level (percent) for a PWM output */
json ds2408::out_event(int i, bool on, int level)
{
	json e = {
		{"pin", i},
		{"on", on},
		{"name", pin_label(i)},
		{"role", pin_role_str(pins[i].role)},
		{"room", pin_room(i)}
	};
	std::string line = "output" +
		Logger::kv("role", pin_role_str(pins[i].role)) +
		Logger::kv("room", pin_room(i)) +
		Logger::kv("name", pin_label(i)) +
		Logger::kv("dev", display_name()) +
		Logger::kv("pin", std::to_string(i)) +
		Logger::kv("on", on ? "1" : "0");
	if (level >= 0) {
		e["level"] = level;
		line += Logger::kv("level", std::to_string(level));
	}
	logger.event(line);
	return e;
}

/* The outputs in diff are as data[PIO_OUT] says now, switched by us or
   by the device itself: an "output" event line per plain output, and
   ACT_DEV_CHANGE with the changed ones, so a script can tell a light
   from a socket without its own table. Called under the device lock. */
void ds2408::out_changed(uint8_t diff, bool by_device)
{
	json changed = json::array();

	for (int i = 0; i < 8; i++) {
		if (!(diff & (1 << i)) || !pin_is_output(i) || cfg[CFG_PIN_ID + i] == CFG_OUT_PWM)
			continue;
		changed.push_back(out_event(i, pin_is_on(i)));
	}
	// the device's own: only when an output changed, not an input bit
	if (by_device && changed.empty())
		return;
	// sent once the device is unlocked, see OwDev::notify_change()
	notify_change(json{
		{"bus", bus},
		{"type", type},
		{"rom", rom.c_str()},
		{"pio", data[PIO_OUT]},
		{"changed", changed}
	});
}

/* Clears the reset flags (0x80, 0x88) of the status register: Write
   Conditional Search Register (0xCC) to 0x8D, as for the PORL bit of a
   DS2408. Newer owSlave firmware keeps them through a latch reset until
   then, so a reset right before one is not missed. */
int ds2408::status_clear()
{
	auto lk = lock();
	uint8_t stat = data[STAT] & ~STAT_WATCHDOG;

	// coverity[sleep] - bus mutex must be held for the whole 1-Wire
	// transaction
	std::lock_guard<std::mutex> lock(ds->mtx);
	// coverity[sleep]
	if (!ds->selectChannel(bus) || !ds->reset())
		return -EIO;
	// coverity[sleep]
	ds->select(addr);
	// coverity[sleep]
	ds->write(0xCC);
	// coverity[sleep]
	ds->write(0x8D);
	// coverity[sleep]
	ds->write(0x00);
	// coverity[sleep]
	ds->write(stat);
	// no answer to it, back to idle
	// coverity[sleep]
	ds->reset();
	if (ds->last_err != 0)
		return -EIO;
	data[STAT] = stat;
#ifdef TESTING
	// the simulated device takes it, as the newer firmware does
	sim_stat &= ~STAT_WATCHDOG;
#endif
	return 0;
}

/* Register read for an alarm, called from the alarm handling. The read
 * also resets the latches on the device, so the ones it got are handed
 * back in latch for the caller to work on, and added to the ones kept
 * for latch.* (a second alarm before they were cleared does not lose
 * the first). The device is flagged for /alarm. Returns what
 * reg_read() returns. */
uint8_t ds2408::alarm_read(uint8_t& latch)
{
	auto lk = lock();
	uint8_t res = reg_read(true);

	latch = last_latch;
	if ((res == 0xaa || res == 0xff) && latch != 0xff)
		latched |= latch;
	alarm = true;
	return res;
}

/* Read DS2408 registers
 * [0] PIO Logic State
 * [1] Output latch
 * [2] Activity latch state
 * [3] Conditional search channel selection (unused)
 * [4] Conditional search polarity selection (unused)
 * [5] Status
 * [6] Status ext 1, used for press time detection
 * [7] Status ext 2
 *
 * Returns 0xaa in case of successful read and latch reset
 * Returns 0xff in case of latch reset issue
 * Returns 0 in case of bus error or timeout -> to be repeated
 * */
uint8_t ds2408::reg_read(bool latch_reset)
{
	auto lk = lock();
	// in the bootloader, see fw_busy
	if (fw_busy)
		return 0;
	uint8_t tmp, err = 0;
	uint8_t retry = REG_RETRY - 1;
	bool ret;
	// the last read failed its CRC, data[] was left alone
	bool crc_bad = false;
	// only the first mismatch of this read is logged
	const unsigned crc_logged = crc_errors;
	uint8_t buf[3];  // Put everything in the buffer so we can compute CRC easily.
	// what the device drove before this read, lost if it was reset
	uint8_t prev_out = data[PIO_OUT];
	bool prev_known = out_known;
	// read data registers
	buf[0] = 0xF0;	// Read PIO Registers
	buf[1] = 0x88;	// LSB address
	buf[2] = 0x00;	// MSB address
	do {
		//wdt_reset(); ??
		/* read latch */
		std::lock_guard<std::mutex> lock(ds->mtx);
		// coverity[sleep]
		ret = ds->selectChannel(bus);
		if (ds->last_err == 0)
			ret = ds->reset();
		if (ret && ds->last_err == 0)
			// coverity[sleep]
			ds->select(addr);
		if (ds->last_err == 0)
			// coverity[sleep]
			ds->write (buf, 3, 0);
		// 3 cmd bytes, 6 data bytes, 2 0xFF, 2 CRC16
		// 1:
		// try this: alway read not running into a watchdog
		// on the slave
		// if (ds->last_err == 0)
		uint8_t rd[10];
		// coverity[sleep]
		ds->read (rd, 10);
#ifndef USE_I2C
		// no bus: a good read of the registers as they are, the status
		// from the simulation
		std::memcpy(rd, data, sizeof(rd));
#ifdef TESTING
		rd[STAT] = sim_stat;
#else
		rd[STAT] = 0x00;
#endif
		uint16_t sim_crc = ~DS2482::crc16(rd, 8, DS2482::crc16(buf, 3, 0));
		rd[8] = sim_crc & 0xff;
		rd[9] = sim_crc >> 8;
#ifdef TESTING
		// or exactly what a test lets the bus answer
		if (!sim_reads.empty()) {
			std::memcpy(rd, sim_reads.front().data(), sizeof(rd));
			sim_reads.erase(sim_reads.begin());
		}
#endif
#endif
		/* a slave slipping a time slot shifts the rest of the bytes,
		   e.g. making up a watchdog status: only take what passes the
		   CRC (command, address and 8 bytes) */
		// all 0xff: no answer at all, retried below as before
		crc_bad = ds->last_err == 0 &&
			!std::all_of(rd, rd + 10, [](uint8_t b) { return b == 0xff; }) &&
			!DS2482::check_crc16(rd, 8, rd + 8, DS2482::crc16(buf, 3, 0));
		if (crc_bad) {
			// marks it in status/1wire.vcd, with the status it claimed
			ds->log_event('E', rd[STAT]);
			if (crc_errors++ == crc_logged) {
				std::string raw;
				for (uint8_t b : rd)
					raw += std::format(" {:02x}", b);
				logger.warn(rom + " register read CRC mismatch:" + raw);
				notify_warn("crc", "register read CRC mismatch:" + raw);
			}
			continue;
		}
		std::memcpy(data, rd, sizeof(rd));
		/* check for valid status register */
		if (data[STAT] != 0xff)
			break;
		if (err == 0)
			err = ds->last_err;
		// if we got here, there is an issue and we
		// will try again
		//delay(5);
	} while (--retry > 0);
	// data[] still holds the previous read: do not take it as this one,
	// nor reset the latches not read. The device keeps its alarm.
	if (crc_bad) {
		logger.warn(rom + " register read failed its CRC on every retry");
		notify_warn("crc_failed", "register read failed its CRC on every retry");
		return 0;
	}
	if (err) {
		if ((retry == 0 || data[STAT] == 0xff) && !latch_reset)
			return 0xff;
	}
	// clear the alarm status, only when asked: any other read (e.g. an
	// uncached BYTE) must not swallow latches an alarm has not read yet
	// copy before the reset below clears data[PIO_LATCH]
	last_latch = data[PIO_LATCH];
	if (latch_reset) {
		logger.verbose(rom + std::format(" latch reset: after register read, LATCH={:#x}", data[PIO_LATCH]));
		tmp = this->latch_reset();
	} else {
		tmp = 0xaa;
	}

	logger.verbose(rom + " " + std::format(" read_regs OUT={:#x} LS={:#x} LATCH={:#x} STAT={:#x}", data[PIO_OUT], data[PIO_LS], last_latch, data[STAT]));
	if (data[STAT] & 0x40) {
		/* status in 5 signals a dimming down */
		pins[0].level = 0;
	}
	if (data[STAT] != 0xff) {
		if (data[STAT] & STAT_WATCHDOG) {
			// the first read after the reset has what to restore,
			// later ones (before the restore) only the reset state
			if (!wdt_pending) {
				wdt_pending = true;
				wdt_out = prev_out;
				wdt_out_known = prev_known;
			}
			out_known = false;
		} else if (!wdt_pending) {
			out_known = true;
			// the device switched an output itself (its own button,
			// a timer): told like one we switched. Not after a reset,
			// that is the watchdog's to restore
			if (prev_known && data[PIO_OUT] != prev_out)
				out_changed(data[PIO_OUT] ^ prev_out, true);
		}
	}

	return tmp;
}

int ds2408::cfg_read()
{
	auto lk = lock();
	if (fw_busy)
		return -1;
	int len = DS2408_CFG_SIZE;

#ifdef USE_I2C
	int i;
	uint8_t tmp[DS2408_CFG_SIZE];

	// the bus lock only for the transfer, cfg is the device's data and
	// updated below under the device lock alone
	{
		std::lock_guard<std::mutex> lock(ds->mtx);
		// coverity[sleep]
		if (!ds->selectChannel(bus))
			return -1;
		ds->reset();
		// coverity[sleep]
		ds->select(addr);
		// coverity[sleep]
		ds->write (0x85);

		for (i = 0; i < DS2408_CFG_SIZE - 1; i++)
			// coverity[sleep]
			tmp[i] = ds->read ();
	}
	std::memcpy(cfg, tmp, DS2408_CFG_SIZE - 1);
	auto_roles();
#endif
	return len;
}

// Writes len bytes of data to the device config, starting at cfg[0].
// Only once that succeeded they are also taken over into this->cfg, so
// the cached copy always matches the device.
// storing the data into EERPOM is done by the device itself, if
// len = DS2408_CFG_SIZE;
// data[21] = 0x55;
int ds2408::cfg_write(const uint8_t* data, int len)
{
	auto lk = lock();
	if (fw_busy)
		return -1;
	int i;

	if (len > DS2408_CFG_SIZE)
		len = DS2408_CFG_SIZE;

	// bus mutex must be held for the whole 1-Wire
	// transaction: the transfer needs exclusive access to the shared
	// bus for its full duration, so releasing the lock mid-transfer
	// isn't an option here
	{
		std::lock_guard<std::mutex> lock(ds->mtx);

		// coverity[sleep] - bus mutex must be held
		if (!ds->selectChannel(bus))
			return -1;
		ds->reset();
		// coverity[sleep] - bus mutex must be held
		ds->select(addr);
		ds->write (0x86);

		for (i = 0; i < len - 1; i++)
			ds->write(data[i]);
	}
	// data may be this->cfg itself, just written back
	if (data != cfg)
		std::memcpy(cfg, data, len);
	auto_roles();
	return len;
}

/*
	owSlave custom command: 0xC5 TYPE PIN VAL1 VAL2, answered with the
	inverted CRC16 over all of it. The bytes are sent as they are given,
	see level_set() for a PWM level in percent.
	cmd (TYPE), see TMR_TYPE_xxx:
	- TMR_TYPE_ON, TMR_TYPE_STOP_DIM: val2 the PWM level 0..254
	- TMR_TYPE_BRIGHTNESS: val1 the current brightness
	- TMR_TYPE_THRESHOLD: val1 the threshold
	- TMR_TYPE_EXTPORT: val1 to DDRC, val2 to PORTC (experimental)
*/
uint8_t ds2408::custom_cmd(uint8_t pio, uint8_t cmd, uint8_t val1, uint8_t val2)
{
	auto lk = lock();
	if (fw_busy)
		return 0xff;
#ifdef USE_I2C
	uint8_t data[5] = { 0xC5, cmd, pio, val1, val2 };
	uint16_t crc;
#endif

#ifndef USE_I2C
	(void)pio;
	(void)cmd;
	(void)val1;
	(void)val2;
#ifdef TESTING
	if (sim_fail)
		return 0xff;
#endif
	return 0xaa;
#else
	logger.verbose(std::format("send cmd {:#x} {:#x} {:#x} {:#x}", data[1], data[2], data[3], data[4]));
	// coverity[sleep] - bus mutex must be held for the whole 1-Wire
	// transaction
	{
	std::lock_guard<std::mutex> lock(ds->mtx);
	// coverity[sleep] - bus mutex must be held
	if (!ds->selectChannel(bus))
		return 0xff;
	// coverity[sleep] - bus mutex must be held
	if (!ds->reset())
		return 0xff;

	// coverity[sleep] - bus mutex must be held
	ds->select(addr);
	for (int i = 0; i < 5; i++) {
		ds->write(data[i]);
		if (ds->last_err != 0)
			break;
	}
	//if (ds->last_err == 0)
	// lets try a pseudo read at least to avoid
	// a hung dev
	crc = ds->read();
	crc |= ds->read() << 8;
	}
	// no bus access, so outside the bus lock above
	uint16_t crc16 = DS2482::crc16(data, 5, 0);
	if (crc == static_cast<uint16_t>(~crc16))
		return 0xAA;
	logger.warn(std::format("CRC mismatch {:#x} <> {:#x}", crc, ~crc16));
	notify_warn("crc", std::format("command CRC mismatch {:#x} <> {:#x}", crc, ~crc16));

	return 0xff;
#endif
}

/*
	level: 0..100 percent, larger values are taken as 100. The device
	takes 0..254, so it is converted here, like the Arduino host did in
	SwitchHandler::setLevel() before calling ds2408xPinSet().
	The level is kept per pin in pins[].level once the device confirmed
	it, for everyone calling this - level.*, PIO.* and the switch handler
	through pin_switch() - to read back.
*/
uint8_t ds2408::level_set(uint8_t pio, uint8_t level)
{
	auto lk = lock();
	uint8_t pct = level > 100 ? 100 : level;
	uint8_t raw = (uint8_t)(pct * 254 / 100);
	/* if setting any level, a level 0 means stop: dimming down from a
	   level, at once when already off - it also frees a pin the device
	   takes as on without a level, see pwm_mask() */
	uint8_t cmd = raw != 0 ? TMR_TYPE_ON :
		pins[pio].level == 0 ? TMR_TYPE_STOP : TMR_TYPE_STOP_DIM;

	logger.debug("set PIO level=" + std::to_string(pct) + "% (" + std::to_string(raw) + ") for PIO " + std::to_string(pio));
	// coverity[sleep] - device lock held for the whole command, see dev_mtx
	if (custom_cmd(pio, cmd, raw, raw) != 0xAA)
		return 0xff;
	uint8_t was = pins[pio].level;
	pins[pio].level = pct;
	// like a switch: the event line (a dimmed light is on too) and
	// the change for the plugins
	if (pct != was && pio < 8)
		notify_change(json{
			{"bus", bus},
			{"type", type},
			{"rom", rom.c_str()},
			{"pio", data[PIO_OUT]},
			{"changed", json::array({ out_event(pio, pct > 0, pct) })}
		});
	return 0xAA;
}

int ds2408::brightness_set(uint8_t brightness)
{
	auto lk = lock();
	this->brightness = brightness;
	// coverity[sleep] - device lock held for the whole command, see dev_mtx
	if (custom_cmd(0, TMR_TYPE_BRIGHTNESS, brightness, 0) != 0xAA)
		return -EAGAIN;
	return 0;
}

int ds2408::threshold_set(uint8_t threshold)
{
	auto lk = lock();
	this->threshold = threshold;
	// coverity[sleep] - device lock held for the whole command, see dev_mtx
	if (custom_cmd(0, TMR_TYPE_THRESHOLD, threshold, 0) != 0xAA)
		return -EAGAIN;
	return 0;
}

int ds2408::extport_set(uint8_t ddr, uint8_t port)
{
	auto lk = lock();
	ext_ddr = ddr;
	ext_port = port;
	ext_known = true;
	// coverity[sleep] - device lock held for the whole command, see dev_mtx
	if (custom_cmd(0, TMR_TYPE_EXTPORT, ddr, port) != 0xAA)
		return -EAGAIN;
	return 0;
}

int ds2408::get_brightness() const
{
	auto lk = lock();
	return brightness;
}

int ds2408::get_threshold() const
{
	auto lk = lock();
	return threshold;
}

uint8_t ds2408::get_last_latch() const
{
	auto lk = lock();
	return last_latch;
}

bool ds2408::watchdog_pending() const
{
	auto lk = lock();
	return wdt_pending;
}

bool ds2408::power_on() const
{
	auto lk = lock();
	return data[STAT] != 0xff && (data[STAT] & STAT_WATCHDOG) == STAT_POWER_ON;
}

int ds2408::watchdog_restore()
{
	auto lk = lock();
	int err = 0;

	if (!wdt_pending)
		return 0;
	wdt_pending = false;
	wdt_count++;
	// first, so a reset flag seen after the restore is a new reset
	// coverity[sleep] - bus mutex must be held
	if (status_clear() != 0)
		err++;
#if DS2408_WDT_RESTORE
	if (wdt_out_known) {
		logger.info(rom + std::format(" watchdog: restoring PIO {:#x}", wdt_out));
		// coverity[sleep] - bus mutex must be held
		if (pio_set(wdt_out) != 0xAA)
			err++;
	} else {
		logger.warn(rom + " watchdog: outputs before the reset unknown, not restored");
	}
	for (uint8_t pio = 0; pio < 8; pio++) {
		if (cfg[CFG_PIN_ID + pio] != CFG_OUT_PWM || pins[pio].level == 0)
			continue;
		logger.info(rom + std::format(" watchdog: restoring level.{} {}%", pio, pins[pio].level));
		if (level_set(pio, pins[pio].level) != 0xAA)
			err++;
	}
#else
	logger.verbose(rom + " watchdog: outputs not restored (DS2408_WDT_RESTORE off)");
#endif
	if (brightness != 0 && brightness_set((uint8_t)brightness) != 0)
		err++;
#if 0
	// 0 is the device's default as well
	if (threshold != 0 && threshold_set((uint8_t)threshold) != 0)
		err++;
	if (ext_known && extport_set(ext_ddr, ext_port) != 0)
		err++;
#endif
	/* reset again by the restore itself, as switching a load pulling
	   the supply does: do not go round in circles, leave the outputs
	   as the device has them */
	if (wdt_pending) {
		wdt_pending = false;
		// coverity[sleep] - bus mutex must be held
		status_clear();
		logger.warn(rom + " reset again by the restore, outputs left as they are");
		return -EAGAIN;
	}
	if (err) {
		logger.warn(rom + std::format(" watchdog: restore incomplete, {} failed", err));
		return -EAGAIN;
	}
	return 0;
}

// --- firmware update, see fw_update.h -----------------------------------

#ifdef TESTING
#define FW_ENTER_MS 1
#define FW_START_MS 1
#else
/* the jump into the bootloader, until it answers */
#define FW_ENTER_MS 100
/* the watchdog reset after BL_CMD_EXIT and the application's start-up */
#define FW_START_MS 1000
#endif
/* programming a page takes the device up to 10 ms, it does not answer
   meanwhile; then its result is read, if not there yet once more */
#define FW_PROG_MS 12
#define FW_RESULT_TRIES 10

/* The owSlave bootloader on the bus, protocol see owbootloader.h. Each
   call one transaction under the bus lock, a page write including the
   programming: the device does not watch the bus meanwhile and would
   take another transaction's read slots for its result. */
class OwBlLink : public FwLink {
	DS2482* ds;
	int bus;
	uint8_t addr[8];

	// the bus lock held
	bool start()
	{
		// coverity[sleep] - bus mutex must be held
		if (!ds->selectChannel(bus)) {
			why = std::format("channel {} not selected, DS2482 error {}", bus, ds->last_err);
			return false;
		}
		// coverity[sleep] - bus mutex must be held
		if (!ds->reset()) {
			why = ds->last_err ? std::format("reset failed, DS2482 error {}", ds->last_err)
				: "no presence pulse";
			return false;
		}
		// coverity[sleep] - bus mutex must be held
		ds->select(addr);
		if (ds->last_err != 0) {
			why = std::format("Match ROM failed, DS2482 error {}", ds->last_err);
			return false;
		}
		return true;
	}

	static std::string hex(const uint8_t* p, size_t n)
	{
		std::string s;

		for (size_t i = 0; i < n; i++)
			s += std::format("{}{:02X}", i ? " " : "", p[i]);
		return s;
	}
public:
	OwBlLink(DS2482* d, int b, const uint8_t* a) : ds(d), bus(b)
	{
		std::memcpy(addr, a, sizeof(addr));
	}

	int info(BlInfo& info) override
	{
		const uint8_t cmd = BL_CMD_INFO;
		uint8_t raw[BL_INFO_SIZE + 2];
		{
			std::lock_guard<std::mutex> lock(ds->mtx);
			if (!start())
				return -EIO;
			// coverity[sleep] - bus mutex must be held
			ds->write(cmd);
			// coverity[sleep] - bus mutex must be held
			ds->read(raw, sizeof(raw));
		}
		if (!DS2482::check_crc16(raw, BL_INFO_SIZE, raw + BL_INFO_SIZE, DS2482::crc16(&cmd, 1, 0))) {
			why = "INFO CRC wrong: " + hex(raw, sizeof(raw));
			return -EIO;
		}
		if (!bl_info_parse(raw, info)) {
			why = "INFO not understood: " + hex(raw, sizeof(raw));
			return -EPROTO;
		}
		why.clear();
		return 0;
	}

	int write_page(uint16_t at, const uint8_t* data, size_t len) override
	{
		std::vector<uint8_t> msg = { BL_CMD_WRITE, (uint8_t)(at & 0xff), (uint8_t)(at >> 8) };
		uint8_t crc[2];

		msg.insert(msg.end(), data, data + len);
		std::lock_guard<std::mutex> lock(ds->mtx);
		if (!start())
			return -EIO;
		// coverity[sleep] - bus mutex must be held
		ds->write(msg.data(), msg.size(), 0);
		// coverity[sleep] - bus mutex must be held
		ds->read(crc, sizeof(crc));
		if (!DS2482::check_crc16(msg.data(), msg.size(), crc, 0)) {
			// anything but BL_CONFIRM drops the page
			// coverity[sleep] - bus mutex must be held
			ds->write(0x00);
			return -EIO;
		}
		// coverity[sleep] - bus mutex must be held
		ds->write(BL_CONFIRM);
		// coverity[sleep] - the device programs, nobody else may use
		// the bus meanwhile, see above
		usleep(FW_PROG_MS * 1000);
		for (int i = 0; i < FW_RESULT_TRIES; i++) {
			// coverity[sleep] - bus mutex must be held
			uint8_t r = ds->read();
			if (r != 0xff)
				return r;
			// coverity[sleep] - see above
			usleep(2000);
		}
		return -ETIMEDOUT;
	}

	int read_page(uint16_t at, uint8_t* data, size_t len) override
	{
		const uint8_t msg[3] = { BL_CMD_READ, (uint8_t)(at & 0xff), (uint8_t)(at >> 8) };
		uint8_t crc[2];
		{
			std::lock_guard<std::mutex> lock(ds->mtx);
			if (!start())
				return -EIO;
			// coverity[sleep] - bus mutex must be held
			ds->write(msg, sizeof(msg), 0);
			// coverity[sleep] - bus mutex must be held
			ds->read(data, len);
			// coverity[sleep] - bus mutex must be held
			ds->read(crc, sizeof(crc));
		}
		return DS2482::check_crc16(data, len, crc, DS2482::crc16(msg, sizeof(msg), 0)) ? 0 : -EIO;
	}

	int exit() override
	{
		uint8_t r;
		{
			std::lock_guard<std::mutex> lock(ds->mtx);
			if (!start())
				return -EIO;
			// coverity[sleep] - bus mutex must be held
			ds->write(BL_CMD_EXIT);
			// coverity[sleep] - bus mutex must be held
			r = ds->read();
		}
		if (r == BL_OK)
			return 0;
		return r == BL_ERR_NOAPP ? -ENOEXEC : -EIO;
	}
};

std::function<std::unique_ptr<FwLink>(ds2408&)> ds2408::fw_link =
	[](ds2408& dev) -> std::unique_ptr<FwLink> {
		// begin() sets them under the device lock, this runs in fw_thread.
		// ds is read under the device lock, not ds->mtx: that one is the
		// bus's (the link takes it for every transfer), it does not
		// guard the pointer, which has to be read to get to it.
		auto lk = dev.lock();
		// coverity[missing_lock] - see above, set once under the device lock
		return std::make_unique<OwBlLink>(dev.ds, dev.bus, dev.addr);
	};

void ds2408::fw_set_status(std::string s)
{
	std::lock_guard<std::mutex> lk(fw_mtx);
	fw_status = std::move(s);
}

bool ds2408::vis_firmware(int) const
{
	return has_feature(0x0109, FEAT_BL);
}

int ds2408::r_firmware(char* buf, size_t size, bool, int)
{
	// readable only where it is listed, see vis_firmware()
	if (!vis_firmware(0))
		return -ENOENT;
	std::lock_guard<std::mutex> lk(fw_mtx);
	int n = std::snprintf(buf, size, "%s\n", fw_status.c_str());

	return n < (int)size ? n : (int)size - 1;
}

int ds2408::firmware_size(int) const
{
	std::lock_guard<std::mutex> lk(fw_mtx);
	return (int)fw_status.size() + 1;
}

/* The file name of the image (Intel HEX or binary), see fw_load(). It
   is loaded and checked here, an error is the answer of the write;
   the update itself runs in fw_thread, see r_firmware() for how it
   goes. */
int ds2408::w_firmware(const char* buf, size_t size, int)
{
	auto lk = lock();
	std::string path(buf, size);
	std::vector<uint8_t> image;
	std::string err;

	if (!vis_firmware(0))
		return -ENOENT;
	while (!path.empty() && (path.back() == '\n' || path.back() == '\r' ||
	       path.back() == '\0' || path.back() == ' '))
		path.pop_back();
	if (path.empty())
		return -EINVAL;
	if (fw_busy)
		return -EBUSY;
	int r = fw_load(path, image, err);
	if (r < 0) {
		logger.warn(rom + " firmware: " + err);
		fw_set_status("error: " + err);
		return r;
	}
	// a finished one: fw_busy is cleared under the device lock as its
	// last step with it, see fw_run()
	if (fw_thread.joinable())
		fw_thread.join();
	fw_busy = true;
	fw_set_status("starting");
	logger.info(rom + std::format(" firmware update: {} ({} bytes)", path, image.size()));
	fw_thread = std::thread(&ds2408::fw_run, this, std::move(image));
	return size;
}

int ds2408::fw_enter()
{
	// called from fw_thread: ds, bus and addr are set by begin()
	auto lk = lock();
	// config control CC_BL_ENTER: done by the device after these
	// three, config_info is not touched
	const uint8_t msg[4] = { 0x86, BL_ENTER_CMD, BL_ENTER_KEY, (uint8_t)~BL_ENTER_KEY };

#ifdef TESTING
	sim_bl_enters++;
#endif
	std::lock_guard<std::mutex> lock(ds->mtx);
	// coverity[sleep] - bus mutex must be held
	if (!ds->selectChannel(bus) || !ds->reset())
		return -EIO;
	// coverity[sleep] - bus mutex must be held
	ds->select(addr);
	// coverity[sleep] - bus mutex must be held
	ds->write(msg, sizeof(msg), 0);
	return ds->last_err == 0 ? 0 : -EIO;
}

/* The update, in fw_thread: into the bootloader (unless it is still in
   it from an update broken off), the image written, back to the
   application. Broken off the device stays in its bootloader, a new
   update can be started. */
void ds2408::fw_run(std::vector<uint8_t> image)
{
	std::unique_ptr<FwLink> link = fw_link(*this);
	BlInfo info;
	std::string err;
	auto fail = [&](const std::string& msg) {
		logger.warn(rom + " firmware update: " + msg);
		fw_set_status("error: " + msg);
		auto lk = lock();
		fw_busy = false;
	};

	fw_set_status("entering bootloader");
	if (link->info(info) < 0) {
		if (fw_enter() < 0)
			return fail("the device does not answer");
		// no lock held: fw_enter() releases the device lock on return
		// (DevLock), fw_run() takes none here
		int tries = FW_INFO_TRIES;
		do {
			// coverity[sleep] - see above
			std::this_thread::sleep_for(std::chrono::milliseconds(FW_ENTER_MS));
			if (link->info(info) == 0)
				break;
			if (!link->why.empty())
				logger.warn(rom + " firmware update: bootloader INFO: " + link->why);
		} while (--tries > 0);
		if (tries == 0)
			return fail(link->why.empty() ? "no bootloader answers"
				: "no bootloader answers (" + link->why + ")");
	}
	logger.info(rom + std::format(" bootloader {}: pages of {} bytes, {} bytes for the application",
		info.version, info.page_size, info.app_size));
	int r = fw_flash(*link, image, [this](int done, int total) {
		fw_set_status(std::format("writing {}/{}", done, total));
	}, err);
	if (r < 0)
		return fail(err + ", the device stays in its bootloader");
	fw_set_status("starting the application");
	r = link->exit();
	if (r < 0)
		return fail(std::string("the application does not start: ") + strerror(-r));
	// the link takes the bus mutex per transfer only, nothing is held
	// coverity[sleep] - no lock held here, see above
	std::this_thread::sleep_for(std::chrono::milliseconds(FW_START_MS));
	{
		auto lk = lock();
		fw_busy = false;
		/* started by a reset: the next read sees it and the outputs
		   are restored as after a watchdog reset, see dev_poll().
		   data[] is the device's, so the device lock is held for the
		   read (always taken before the bus mutex, see OwDev). */
		// coverity[sleep] - device lock must be held, see above
		reg_read(false);
	}
	logger.info(rom + std::format(" firmware update done, {} bytes", image.size()));
	fw_set_status(std::format("done, {} bytes", image.size()));
}
