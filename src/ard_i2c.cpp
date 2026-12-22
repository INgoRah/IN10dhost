#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h> // for usleep
#include <sys/ioctl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>

#include <algorithm>
#include <cmath>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <cstdint>

#include <fuse3/fuse.h>
#include "parse.h"
#include "main.h"
#include "fs.h"
#include "ard_i2c.h"
#include "ds2408.h"
#include "ds1820.h"
#include "switch_handler.h"

#define ARD_I2C_ADDR 0x2f

extern OwDevices ow;

enum {
	SRC_CHANGE = 0,
	DST_CHANGE = 1,
	TEMP_CHANGE = 2,
	BRIGHTNESS_CHANGE,
	DIMMING_DOWN,
	HUMIDITY_CHANGE,
	POWER_IMP = 6,
	SYS_START = 7
};

// pwr_total has never had a read/write handler (no case for it ever
// matched here, and OwDev's own fs_read/fs_write do not recognize it
// either), so its row has no callbacks - it still shows up in
// getattr()/readdir() the same as before, reads/writes still fall
// through to OwDev::fs_read()/fs_write() same as before
//
// out-of-line definition of the private static members declared in
// ard_i2c.h; this counts as class scope for access control, so it can
// take the address of the private handlers below directly
const FsEntry<Ard_i2c> Ard_i2c::table[] = {
	{ "mode", 3, 0, false, nullptr, nullptr, &Ard_i2c::r_mode, &Ard_i2c::w_mode },
	// power_total before power: rows match as substrings of the path,
	// so "power" would also claim .../power_total
	{ "power_total", 8, 0, false, nullptr, nullptr, &Ard_i2c::r_pow_total, &Ard_i2c::w_pow_total },
	{ "power_last_hour", 8, 0, false, nullptr, nullptr, &Ard_i2c::r_last_hour, nullptr },
	{ "power_last_day", 8, 0, false, nullptr, nullptr, &Ard_i2c::r_last_day, nullptr },
	{ "power", 4, 0, false, nullptr, nullptr, &Ard_i2c::r_power, nullptr },
	{ "test", 2, 0, false, nullptr, nullptr, nullptr, &Ard_i2c::w_test },
	{ "int_min", 6, 0, false, nullptr, nullptr, &Ard_i2c::r_int_min, nullptr },
	{ "int_max", 6, 0, false, nullptr, nullptr, &Ard_i2c::r_int_max, nullptr },
	{ "int_avg", 6, 0, false, nullptr, nullptr, &Ard_i2c::r_int_avg, nullptr },
};
const size_t Ard_i2c::n_table = sizeof(Ard_i2c::table) / sizeof(Ard_i2c::table[0]);

json Ard_i2c::to_json() const {
	auto lk = lock();
	json j = OwDev::to_json(); // Get base class fields
	j["mode"] = mode; // Add specific field
	j["power_total"] = power_total; // Add specific field
	// where the running hour and day started, see energy_tick()
	if (!day_key.empty())
		j["energy"] = {
			{ "hour", hour_key }, { "hour_start", hour_start }, { "hour_partial", hour_partial },
			{ "day", day_key }, { "day_start", day_start }, { "day_partial", day_partial },
			{ "last_hour", last_hour_wh }, { "last_day", last_day_wh },
			{ "last_day_key", last_day_key }, { "last_day_partial", last_day_partial },
			{ "saved", (long long)std::time(nullptr) } };

	return j;
};

void Ard_i2c::from_json(const json& j) {
	auto lk = lock();
	OwDev::from_json(j); // Delegate common fields to base
	if (j.contains("mode")) {
		j.at("mode").get_to(mode);
	}
	if (j.contains("power_total")) {
		j.at("power_total").get_to(power_total);
	}
	auto e = j.find("energy");
	if (e != j.end() && e->is_object()) {
		auto str = [&](const char* k, std::string& v) {
			auto it = e->find(k);
			if (it != e->end() && it->is_string())
				v = it->get<std::string>();
		};
		auto num = [&](const char* k, int& v) {
			auto it = e->find(k);
			if (it != e->end() && it->is_number_integer())
				v = it->get<int>();
		};
		auto flag = [&](const char* k, bool& v) {
			auto it = e->find(k);
			if (it != e->end() && it->is_boolean())
				v = it->get<bool>();
		};
		str("hour", hour_key);
		str("day", day_key);
		str("last_day_key", last_day_key);
		flag("last_day_partial", last_day_partial);
		num("hour_start", hour_start);
		num("day_start", day_start);
		num("last_hour", last_hour_wh);
		num("last_day", last_day_wh);
		flag("hour_partial", hour_partial);
		flag("day_partial", day_partial);
		auto it = e->find("saved");
		if (it != e->end() && it->is_number_integer())
			saved_at = it->get<long long>();
	}
}

void Ard_i2c::energy_tick(std::time_t now)
{
	auto lk = lock();
	auto key = [](std::time_t t, const char* fmt) {
		std::tm tm{};
		char b[16];
		localtime_r(&t, &tm);
		std::strftime(b, sizeof(b), fmt, &tm);
		return std::string(b);
	};
	std::string h = key(now, "%FT%H"), d = key(now, "%F");
	// an hour/day only counts when it is the one right before: one
	// saved before a longer stop missed what happened meanwhile
	std::string prev_h = key(now - 3600, "%FT%H");
	std::tm y{};
	localtime_r(&now, &y);
	y.tm_mday -= 1;
	y.tm_hour = 12;
	y.tm_isdst = -1;
	std::string prev_d = key(std::mktime(&y), "%F");
	// the first call after a start: an end that is past now was not
	// seen, what was counted up to it is less than all
	bool first = !ticked;
	ticked = true;
	// in10dfs was down longer than a restart takes: impulses of that
	// time are missing in the running hour/day
	if (first && (saved_at == 0 || now - saved_at > 120)) {
		if (hour_key == h)
			hour_partial = true;
		if (day_key == d)
			day_partial = true;
	}

	auto line = [this](const char* what, const std::string& when, int start, bool partial) {
		if (start < 0 || power_total < start)
			return -1;
		int wh = power_total - start;
		logger.event("power" + Logger::kv(what, when) +
			Logger::kv("wh", std::to_string(wh)) +
			Logger::kv("total", std::to_string(power_total)) +
			(partial ? Logger::kv("partial", "1") : ""));
		return wh;
	};
	if (hour_key != h) {
		bool seen = hour_key == prev_h;
		if (seen) {
			int wh = line("hour", hour_key.substr(11, 2), hour_start, hour_partial || first);
			if (wh >= 0)
				last_hour_wh = wh;
		}
		// its start was seen only when the hour before ended here
		hour_partial = !seen || first;
		hour_key = h;
		hour_start = power_total;
	}
	if (day_key != d) {
		bool seen = day_key == prev_d;
		if (seen) {
			int wh = line("day", day_key, day_start, day_partial || first);
			if (wh >= 0) {
				last_day_wh = wh;
				last_day_key = day_key;
				last_day_partial = day_partial || first;
			}
		}
		day_partial = !seen || first;
		day_key = d;
		day_start = power_total;
	}
}

Ard_i2c::Ard_i2c()
{
	lastSeq = 0xff;
	this->type = "ard_i2c";
	this->mode = 0;
	this->power = 0;
	this->power_total = 0;
}

Ard_i2c::Ard_i2c(std::string rom) : OwDev(std::move(rom))
{
	// initialize members (can't delegate to default when also initializing base OwDev)
	lastSeq = 0xff;
	this->type = "ard_i2c";
	this->power = 0;
	this->power_total = 0;
}

#ifdef USE_I2C
int i2c_write(int fd, uint8_t cmd)
{
	struct i2c_msg msg = {
		.addr = ARD_I2C_ADDR,
		.flags = 0,
		.len = 1,
		.buf = &cmd
	};
	struct i2c_rdwr_ioctl_data rdwr = {
		.msgs = &msg,
		.nmsgs = 1,
	};
	return ioctl(fd, I2C_RDWR, &rdwr);
}

/* i2c read one byte */
uint8_t i2c_read(int fd)
{
	uint8_t d;
	int ret;

	/* this can result in a timeout (ret == 0) */
	struct i2c_msg msgs[1] = {
		{
			.addr = 0,
			.flags = I2C_M_RD,
			.len = 1,
			.buf = &d
		}
	};

	msgs[0].addr = ARD_I2C_ADDR;
	struct i2c_rdwr_ioctl_data rdwr = {
		.msgs = msgs,
		.nmsgs = 1,
	};
	ret = ioctl(fd, I2C_RDWR, &rdwr);
	if (ret < 0) {
		return 0xff;
	}

	return d;
}

/* set the read pointer to reg and read one byte in one transfer
   (repeated start), so a register pointer changed in between by the
   Arduino itself does not matter */
int i2c_read_reg(int fd, uint8_t reg, uint8_t* val)
{
	uint8_t wbuf[2] = { 0xE1, reg };
	struct i2c_msg msgs[2] = {
		{
			.addr = ARD_I2C_ADDR,
			.flags = 0,
			.len = 2,
			.buf = wbuf
		},
		{
			.addr = ARD_I2C_ADDR,
			.flags = I2C_M_RD,
			.len = 1,
			.buf = val
		}
	};
	struct i2c_rdwr_ioctl_data rdwr = {
		.msgs = msgs,
		.nmsgs = 2,
	};
	return ioctl(fd, I2C_RDWR, &rdwr);
}

int i2c_read_data(int fd, uint8_t* buf, uint16_t size) {
	struct i2c_msg msg = {
		.addr = ARD_I2C_ADDR,
		.flags = I2C_M_RD,
		.len = size,
		.buf = buf
	};
	struct i2c_rdwr_ioctl_data rdwr = {
		.msgs = &msg,
		.nmsgs = 1,
	};
	return ioctl(fd, I2C_RDWR, &rdwr);
}

int i2c_write_data(int fd, uint8_t* buf, uint16_t size)
{
	struct i2c_msg msg = {
		.addr = ARD_I2C_ADDR,
		.flags = 0,
		.len = size,
		.buf = buf
	};
	struct i2c_rdwr_ioctl_data rdwr = {
		.msgs = &msg,
		.nmsgs = 1,
	};
	return ioctl(fd, I2C_RDWR, &rdwr);
}
#endif

void Ard_i2c::begin(bool soft)
{
	(void)soft;
	logger.info("starting arduino");
#ifdef USE_I2C
#if 0
	// check status / fifo
	uint8_t val;
	do {
		i2c_write_data(ad_fd, 0xe2, 0xa8);
		val = i2c_read(ad_fd);
	} while ((val & 0x01) != 0);
	close(ad_fd);
#endif
#endif
	set_mode(mode);
}

void Ard_i2c::end()
{
}

void Ard_i2c::set_mode(int mode)
{
	auto lk = lock();
	this->mode = mode;
#ifdef USE_I2C
	int fd = open("/dev/i2c-0", O_RDWR);
	if (fd < 0) {
		logger.error("error opening arduino");
		return;
	}
	uint8_t buf[] = { 0x69, (uint8_t)(mode & 0xff) };
	int ret = i2c_write_data(fd, buf, 2);
	buf[0] = 0xE1;
	i2c_write_data(fd, buf, 1);
	close(fd);
	if (ret < 0)
		// not up yet: mode_check() sets it once it answers
		logger.warn(std::format("Arduino does not take mode {:#x}: {}", mode, strerror(errno)));
	else
		logger.verbose(std::format("set mode AD={:#x}", mode));
#endif
}

/* the longest the Arduino is busy on a bus with one alarm (search,
   switching with retries) */
#define ARD_HANDOVER_MS 500

void Ard_i2c::takeover(int mode)
{
#ifdef USE_I2C
	uint8_t cur = 0xff;
	int fd = open("/dev/i2c-0", O_RDWR);
	int ret = -1;

	if (fd >= 0) {
		ret = i2c_read_reg(fd, 0x69, &cur);
		close(fd);
	}
	set_mode(mode);
	if (ret < 0) {
		logger.warn("Arduino does not answer, mode set once it does");
	} else if (cur == (uint8_t)mode) {
		logger.info(std::format("Arduino already in mode {:#x}", mode));
	} else {
		logger.info(std::format("Arduino was in mode {:#x}, now {:#x}: waiting {} ms for it to leave the buses",
			cur, mode, ARD_HANDOVER_MS));
		// coverity[sleep] - bus mutex must be held
		usleep(ARD_HANDOVER_MS * 1000);
	}
#else
	set_mode(mode);
#endif
}

bool Ard_i2c::mode_check()
{
#ifdef USE_I2C
	auto lk = lock();
	uint8_t cur;
	int fd = open("/dev/i2c-0", O_RDWR);

	if (fd < 0)
		return false;
	int ret = i2c_read_reg(fd, 0x69, &cur);
	// the read pointer back to the alarm status, as set_mode() leaves it
	uint8_t ptr = 0xE1;
	i2c_write_data(fd, &ptr, 1);
	close(fd);
	if (ret < 0)
		return false;
	if (cur != (uint8_t)mode) {
		logger.warn(std::format("Arduino in mode {:#x}, not {:#x} (restarted?): set again", cur, mode));
		set_mode(mode);
	}
#endif
	return true;
}

#ifdef USE_I2C
// Helper to mimic JS delay(ms)
void delay_ms(int ms) {
	usleep(ms * 1000);
}
#endif

/* Returns 1 if the Arduino has more queued (read again), 0 if done,
   -1 on error */
int Ard_i2c::interrupt() {
#ifdef USE_I2C
	HrClock::time_point tp = HrClock::now();
	int fd = open("/dev/i2c-0", O_RDWR);

	if (fd < 0) {
		logger.warn("Arduino open failed");
		return -1;
	}
	// not locked as a whole: the alarm handling below locks the alarming
	// devices, so only this device's own members are touched under lock
	int cur_mode;
	{
		auto lk = lock();
		cur_mode = mode;
	}
	if (cur_mode == 0x10) {
		// read the alarm status which releases the gpio ("interrupts")
		uint8_t status;
		int ret = i2c_read_reg(fd, 0xA8, &status);

		close(fd);
		if (ret < 0 || status == 0xff) {
			// no answer, the line stays low and we get called again
			logger.warn(std::format("Arduino status read failed ({})", ret));
			return -1;
		}
		if (status & 0x20) {
			// STAT_START: it is back in the mode of its EEPROM and
			// waits for ours before it uses the buses itself
			logger.info("Arduino started, mode set again");
			set_mode(cur_mode);
		}
		// bit 0..3: one bit per bus with an alarm
		uint8_t buses = status & 0x0f;
		for (int bus = 0; bus < MAX_BUS; bus++) {
			if ((buses & (1 << bus)) == 0)
				continue;
			// coverity[sleep] - mutex must be held
			ow.alarmHandler(bus);
			auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(HrClock::now() - tp);
			{
				auto lk = lock();
				if (duration < min_dur)
					min_dur = duration;
				if (duration > max_dur)
					max_dur = duration;
				sum_dur += duration;
				dur_count++;
				if (duration > std::chrono::milliseconds(500)) {
					logger.warn(std::format("Arduino interrupt handling took {} ms", duration.count()));
				}
			}
			// any other alarming family on that bus
			// coverity[sleep] - bus mutex must be held
			ow.alarmHandler(bus, 0xff);
		}
		if (status & 0x10) {
			auto lk = lock();
			// power interval
			power_total += 2;
			// store time ...
			HrClock::time_point now = HrClock::now();
			double diff = std::chrono::duration<double>(now - last_imp).count(); // in seconds
			last_imp = now;
			/*
			We receive 500 impulses per 1 kWh
			With the diff in seconds to the previous impulse we
			can estimated the usage
			*/
			power = (int)(1000 * (3600 / diff) / 500);
			alarm = true;
			// each impulse for the plugins (a database), not the journal;
			// the first after the start has no interval yet
			if (diff < 24 * 3600)
				logger.point("meter" + Logger::kv("dev", display_name()) +
					Logger::kv("w", std::to_string(power)) +
					Logger::kv("total", std::to_string(power_total)));
		}
		// 0x40: more queued (one power impulse per read)
		return (status & 0x40) ? 1 : 0;
	}
#if 0
	events(fd);
#endif
	close(fd);
#endif
	return 0;
}

#if 0
void Ard_i2c::events(int fd, OwDevices* ow)
{
#ifdef USE_I2C
	uint8_t rbuf[10];
	uint8_t buf[2];
	int cnt;
	int err = 0;
	int act = 0;
	uint8_t stat = 0;
	do {
		if (err) {
			printf("Error case @%d...\n", act);
		}
		// act 1: check alarm status / acquire SW lock
		buf[0] = 0xE2;
		buf[1] = 0xA8;
		i2c_write_data(fd, buf, 2);
		delay_ms(1);
		// act 2: read status
		rbuf[0] = i2c_read(fd);
		act = 2;
		if (rbuf[0] == 0xff) {
			i2c_write(fd, 0xEF); // Release lock
			delay_ms(10);
			err++;
			continue;
		}
		if ((rbuf[0] & 0x40) == 0x0) {
			i2c_write(fd, 0xEF); // Release lock
			//printf("no event\n");
			return;
		}
		// act 3: request event data, CMD_EVT_DATA
		i2c_write(fd, 0x01);
		cnt = 50;
		do {
			delay_ms(1);
			// act 4: check for status STAT_BUSY = 0x1
			rbuf[0] = i2c_read(fd);
			if (rbuf[0] == 0xff)
				continue;
			// STAT_NO_DATA = 0x80
			if ((rbuf[0] & 0x80) == 0x80) {
				printf("no data / handled before? %02x\n", rbuf[0]);
				i2c_write(fd, 0xEF); // Release lock
				return;
			}
		} while (cnt-- > 0 && (rbuf[0] == 0xC0));

		act = 5;
		// Select data register
		i2c_write(fd, 0x96);
		// Read 10 bytes of event data
		if (i2c_read_data(fd, rbuf, 10) < 0) {
			err++;
			continue;
		}

		// Parse data
		uint8_t seq   = rbuf[7];
		uint8_t chk   = rbuf[8];
		stat		  = rbuf[9];

		act = 6;
		if (chk != 0xaa) {
			printf("seq received = %02x / chk = %02x\n", seq, chk);
			err++;
			continue;
		}
		// Acknowledge (ends the lock)
		buf[0] = 0x78;
		buf[1] = seq;
		i2c_write_data(fd, buf, 2);

		// Logic for sequence tracking
		if (lastSeq == 0xff) {
			lastSeq = seq;
		} else {
			uint8_t targetSeq = lastSeq + 1;
			if (targetSeq == 0x80) targetSeq = 1;
			if (targetSeq < seq) {
				printf("Sequence missing prev: %02x now: %02x\n", lastSeq, seq);
			}
			if (lastSeq == seq && err == 0) {
				printf("got this already: %02x, stat=%02x\n", lastSeq, stat);
			}
			if (err) {
				printf("%02x: Error recovered\n", lastSeq);
				err = 0;
			}
			lastSeq = seq;
		}
		printf("Event found: seq=%X ", seq);
		for (int i = 0; i < 10; i++) {
			printf("%02X ", rbuf[i]);
		}
		printf("\n");
		/*
		uint8_t bus	 = rbuf[1];
		uint8_t id	 = rbuf[2];
		uint8_t latch = rbuf[3];
		uint8_t press = rbuf[4];
		// if type = 2 -> temp = d / 16
		uint16_t d	= (rbuf[5] << 8) | rbuf[6];
		*/
		// updateOwState(t, b, a, press, latch, d); // Call your logic here
		// find by bus and device id
		OwDev* dev = owner->find(rbuf[1], rbuf[2], 0xff);
		if (dev) {
			uint8_t type = rbuf[0];
			switch (type) {
				case SRC_CHANGE:
				case DST_CHANGE:
					if (dev->addr[0] == 0x29) {
						((ds2408*)dev)->data[PIO_LS] = rbuf[3];
						((ds2408*)dev)->data[PIO_TIME] = rbuf[4];
					}
					break;
				default:
					printf("event type: %02x found device\n", type);
					printf("found device %s\n", dev->type.c_str());
					if (dev->addr[0] == 0x28 && type == 2) {
						//dev->update(d);
					}
			}
		}
		if ((stat & 0x40) == 0)
			break;
		delay_ms(10);
	} while (stat & 0x40);
#else
	(void)fd;
#endif
}
#endif

std::vector<std::string> Ard_i2c::fs_dir(string& path) const
{
	auto lk = lock();
	std::vector<std::string> dir = OwDev::fs_dir(path);
	std::vector<std::string> extra = fs_table::dir(*this, table, n_table, path);
	dir.insert(dir.end(), extra.begin(), extra.end());
	return dir;
}

int Ard_i2c::fs_attr(std::string& path) const
{
	auto lk = lock();
	int r = fs_table::attr(*this, table, n_table, path);
	if (r != fs_table::NOT_FOUND)
		return r;
	return OwDev::fs_attr(path);
}

// The fs_table.h handlers below are only called from fs_read()/
// fs_write()/fs_dir(), which already hold the device lock. They take it
// again (it is recursive) because static analysis cannot follow the call
// through the table's member pointers and would see unguarded access.
int Ard_i2c::r_mode(char* buf, size_t, bool, int)
{
	auto lk = lock();
	std::sprintf(buf, "%d", mode);
	return std::strlen(buf);
}

int Ard_i2c::w_mode(const char* buf, size_t size, int)
{
	auto lk = lock();
	try {
		uint8_t tmp = (uint8_t)(parse_num(buf, size) & 0xff);
		logger.log(LogLevel::DEBUG, "write mode, set val=" + std::to_string(tmp));
		set_mode(tmp);
		return size;
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
}

void Ard_i2c::meter_days(int& today, bool& today_partial, int& yesterday, bool& yesterday_partial,
	std::time_t now) const
{
	auto lk = lock();
	if (now == 0)
		now = std::time(nullptr);
	auto key = [](std::time_t t) {
		std::tm tm{};
		char b[16];
		localtime_r(&t, &tm);
		std::strftime(b, sizeof(b), "%F", &tm);
		return std::string(b);
	};
	std::tm y{};
	localtime_r(&now, &y);
	y.tm_mday -= 1;
	y.tm_hour = 12;
	y.tm_isdst = -1;
	today = day_key == key(now) && day_start >= 0 && power_total >= day_start ? power_total - day_start : -1;
	today_partial = day_partial;
	bool yd = last_day_wh >= 0 && last_day_key == key(std::mktime(&y));
	yesterday = yd ? last_day_wh : -1;
	yesterday_partial = yd && last_day_partial;
}

bool Ard_i2c::meter_get(int& w, int& total) const
{
	auto lk = lock();

	total = power_total;
	w = 0;
	if (last_imp == HrClock::time_point{})
		return false;
	double since = std::chrono::duration<double>(HrClock::now() - last_imp).count();
	// 500 impulses per kWh: 2 Wh each
	int cap = since > 0 ? (int)std::lround(2.0 * 3600 / since) : power;
	w = std::min(power, cap);
	return true;
}

int Ard_i2c::r_last_hour(char* buf, size_t, bool, int)
{
	auto lk = lock();
	if (last_hour_wh < 0)
		return -ENODATA;
	std::sprintf(buf, "%d", last_hour_wh);
	return std::strlen(buf);
}

int Ard_i2c::r_last_day(char* buf, size_t, bool, int)
{
	auto lk = lock();
	if (last_day_wh < 0)
		return -ENODATA;
	std::sprintf(buf, "%d", last_day_wh);
	return std::strlen(buf);
}

int Ard_i2c::r_power(char* buf, size_t, bool, int)
{
	auto lk = lock();
	std::sprintf(buf, "%d", power);
	alarm = false;

	return std::strlen(buf);
}

// Sets the energy counter, in Wh like it counts (2 Wh per meter
// impulse), e.g. to match the meter's reading
int Ard_i2c::w_pow_total(const char* buf, size_t size, int)
{
	auto lk = lock();
	std::string s(buf, size);
	size_t end = 0;
	long long v;

	try {
		v = std::stoll(s, &end);
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
	// only a trailing newline or NUL may follow the number
	while (end < s.size() && (s[end] == '\n' || s[end] == '\r' || s[end] == '\0'))
		end++;
	if (end != s.size() || v < 0 || v > 99999999)
		return -EINVAL;
	power_total = (int)v;
	logger.info(std::format("{} power_total set to {} Wh", rom, power_total));
	return size;
}

int Ard_i2c::r_pow_total(char* buf, size_t, bool, int)
{
	auto lk = lock();
	std::sprintf(buf, "%d", power_total);
	alarm = false;
	return std::strlen(buf);
}

int Ard_i2c::w_test(const char* buf, size_t size, int)
{
	auto lk = lock();
	try {
		uint8_t tmp = (uint8_t)(parse_num(buf, size) & 0xff);
		logger.log(LogLevel::DEBUG, "write test, set val=" + std::to_string(tmp));
#ifdef USE_I2C
		int fd = open("/dev/i2c-0", O_RDWR);
		if (fd < 0)
			return 0;
		uint8_t out[] = { 0xde, (uint8_t)(tmp & 0xff) };
		i2c_write_data(fd, out, 2);
		close(fd);
#endif
		return size;
	} catch (const std::invalid_argument&) {
		return -EINVAL;
	} catch (const std::out_of_range&) {
		return -EINVAL;
	}
}

int Ard_i2c::r_int_min(char* buf, size_t, bool, int)
{
	auto lk = lock();
	// min_dur sits at its ::max() sentinel until the first sample
	std::sprintf(buf, "%d", dur_count ? (int)min_dur.count() : 0);
	return std::strlen(buf);
}

int Ard_i2c::r_int_max(char* buf, size_t, bool, int)
{
	auto lk = lock();
	std::sprintf(buf, "%d", (int)max_dur.count());
	return std::strlen(buf);
}

int Ard_i2c::r_int_avg(char* buf, size_t, bool, int)
{
	auto lk = lock();
	std::sprintf(buf, "%d", dur_count ? (int)(sum_dur.count() / dur_count) : 0);
	return std::strlen(buf);
}

int Ard_i2c::fs_read(string& path, char* buf, size_t size, bool uncached)
{
	auto lk = lock();
	int r = fs_table::read(*this, table, n_table, path, buf, size, uncached);
	if (r != fs_table::NOT_FOUND)
		return r;
	return OwDev::fs_read(path, buf, size, uncached);
}

int Ard_i2c::fs_write(string& path, const char* buf, size_t size)
{
	auto lk = lock();
	int r = fs_table::write(*this, table, n_table, path, buf, size);
	if (r != fs_table::NOT_FOUND)
		return r;
	return OwDev::fs_write(path, buf, size);
}
