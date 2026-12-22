#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fstream>
#include <filesystem>
#include <unistd.h>
#include <vector>
#include <fuse3/fuse.h>
#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "main.h"
#include "fs.h"
#include "ds2482.h"
#include "ow_devices.h"
#include "ds2408.h"
#include "ds1820.h"
#include "ds2450.h"
#include "ard_i2c.h"
#include "switch_handler.h"

extern OwDevices ow;
extern DS2482 ds;
extern SwitchHandler swHdl;
// ow_devices.cpp, the config loading
std::unique_ptr<OwDev> make_device_from_json(const json& j);
extern SwitchHandler swHdl;

#if 0
class MockDS2482 : public DS2482 {
public:
    // MOCK_METHOD(Return, Name, (Arguments), (Qualifiers))
    MOCK_METHOD(bool, search, (uint8_t *newAddr, bool search_mode), ());
};

MockDS2482 mds;
#endif
extern void fs_init(fuse_operations* fs_ops);
static struct fuse_operations fs_ops = {};

class DevTest : public ::testing::Test {
protected:
    void SetUp() override {
		fs_init(&fs_ops);
        ow.init();
		ow.begin();
    }
};

/*
== Ch 0 ==
#1: 20 2 0 FD FF 66 77 34
#2: 28 5 0 FA FF 66 77 C6
#3: 29 8 0 F7 FF 66 77 2C
#4: 29 2 0 FD FF 66 77 F8
#5: 29 6 0 F9 FF 66 77 2A
#6: 29 1 0 FE FF 66 77 29
#7: 29 5 0 FA FF 66 77 FB
#8: 29 3 0 FC FF 66 77 40
8 devs found
== Ch 1 ==
#1: 28 7 1 F8 FE 66 77 C9
#2: 29 4 1 FB FE 66 77 25
#3: 29 C 1 F3 FE 66 77 98
#4: 29 2 1 FD FE 66 77 9E
#5: 29 1 1 FE FE 66 77 4F
#6: 29 5 1 FA FE 66 77 9D
#7: 29 3 1 FC FE 66 77 26
#8: 29 B 1 F4 FE 66 77 9B
#9: 29 7 1 F8 FE 66 77 F4
9 devs found
== Ch 2 ==
#1: 28 4 2 FB FD 66 77 B2
#2: 28 1 2 FE FD 66 77 D8
#3: 29 4 2 FB FD 66 77 8F
#4: 29 2 2 FD FD 66 77 34
#5: 29 6 2 F9 FD 66 77 E6
#6: 29 1 2 FE FD 66 77 E5
#7: 29 5 2 FA FD 66 77 37
#8: 29 3 2 FC FD 66 77 8C
#9: 29 7 2 F8 FD 66 77 5E
*/
TEST_F(DevTest, add_devices)
{
	char buf[18];
	int pos = 3;
	uint8_t  adr[8] = { 0x28, 0x5, 0x1, 0xFA, 0xFE, 0x66, 0x77, 0xff};
	// Note: the last is the CRC which will be updated to 0xA0
	sprintf(buf, "%02X.", adr[0]);
	for (int j = 1; j < 8; j++) {
		sprintf(&buf[pos], "%02X", adr[j]);
		pos += 2;
	}
	//printf("Adding device %s and checking...", buf);
	EXPECT_EQ(ow.find(1, 5, 0x28), nullptr);
	ow.update_device(1, buf);
	ow.update_data();
	EXPECT_NE(ow.find(1, 5, 0x28), nullptr);
	EXPECT_NE(ow.find(0x280501fafe6677a0), nullptr);
	EXPECT_NE(ow.find("28.0501FAFE6677A0"), nullptr);
	EXPECT_EQ(ow.find(1, 5), nullptr);
	// do not find this:
	EXPECT_EQ(ow.find(0, 5), nullptr);
	EXPECT_EQ(ow.find(0x290701F8FE6677F4), nullptr);
	EXPECT_EQ(ow.find(1, 7), nullptr);

	//printf("adding device 29.0200FDFF6677F8...");
	ow.update_device(0, "29.0200FDFF6677F8");
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_device(0, "20.0200F8FE6677F4");
	ow.update_data();
	EXPECT_NE(ow.find(0, 2), nullptr);
	EXPECT_NE(ow.find(0x290200FDFF6677F8), nullptr);
	EXPECT_NE(ow.find(1, 7), nullptr);
	EXPECT_NE(ow.find(0x290701F8FE6677F4), nullptr);
	// wildcard type: matches on bus+id alone
	EXPECT_NE(ow.find(0, 2, 0xff), nullptr);

	// list all 3 devices
    std::vector<OwDev*>  devs = ow.list_devices(1);
	EXPECT_EQ(devs.size(), 2);
    devs = ow.list_devices(0);
	EXPECT_EQ(devs.size(), 2);
	// add again and check no duplicates
	ow.update_device(0, "29.0200FDFF6677F8");
	ow.update_data();
	ow.begin();
	devs = ow.list_devices(0);
	EXPECT_EQ(devs.size(), 2);

	// dump the recorded 1-Wire trace through the real FUSE read path
	// (matches the size fs_getattr advertises for /status/1wire.vcd)
	// buf size is AI generated
	std::vector<char> vcd_buf(218 + 1024 * 30);
	int vcd_res = fs_ops.read("/status/1wire.vcd", vcd_buf.data(), vcd_buf.size(), 0, nullptr);
	EXPECT_GT(vcd_res, 0);
	std::ofstream out("1wire.vcd", std::ios::binary);
	out.write(vcd_buf.data(), vcd_res);
}

TEST_F(DevTest, Polling)
{
	char buf[8];
	int res;

	// add a device with poll interval of 5 seconds
	ow.update_device(0, "28.0501FAFE6677A0");
	ow.update_data();
	// uncached is accessing the device
	ow.begin();
	res = fs_ops.read("/28.0501FAFE6677A0/poll", buf, 5, 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_STREQ(buf, "0");
	ow.dev_poll();
	res = ow.dev_poll();
	// no polling (no device)
	EXPECT_EQ(res, -1);

	sprintf(buf, "%d", 1);
	// initialize
	// @0
	ow.poll_time();
	usleep(500*1000);
	res = fs_ops.write("/28.0501FAFE6677A0/poll", buf, strlen(buf), 0, nullptr);
	res = fs_ops.read("/28.0501FAFE6677A0/poll", buf, 5, 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_STREQ(buf, "1");
	// let the device poll in between the seconds
	// @500 ms
	ow.dev_poll();
	res = ow.poll_time();
	EXPECT_LE(res, 500);
	usleep(250*1000);
	// @750 ms
	// no polling device yet
	res = ow.poll_time();
	// remaining 250 not polling yet
	EXPECT_LE(res, 250);
	res = ow.dev_poll();
	// device still needs 500 ms till polling
	EXPECT_EQ(res, 0);
	usleep(250*1000);
	res = ow.poll_time();
	// @1000 ms
	// seconds polling
	res = ow.dev_poll();
	// TODO add a plugin action and check it is called or at least
	// returning 1
	//EXPECT_EQ(res, 1);
	// device should poll now
	usleep(500*1000);
	// @1500 ms
	// device should poll now
	res = ow.dev_poll();
	EXPECT_EQ(res, 1);
	// now the remaining for the second
	res = ow.poll_time();
	EXPECT_LE(res, 500);
	usleep(500*1000);
	res = ow.poll_time();
	EXPECT_EQ(res, 0);
	ow.dev_poll();
}

TEST_F(DevTest, AlarmPoll)
{
	int res;
	uint8_t saved_mode = swHdl.mode;

	// disabled: cache.poll <= 0
	ow.set_poll(0);
	res = ow.alarm_poll();
	EXPECT_EQ(res, -1);

	// disabled: MODE_ALRAM_POLLING bit off, even with cache.poll set
	ow.set_poll(1);
	swHdl.mode &= ~MODE_ALRAM_POLLING;
	res = ow.alarm_poll();
	EXPECT_EQ(res, -1);

	// enabled, but not due yet (init() just reset the internal timer)
	swHdl.mode |= MODE_ALRAM_POLLING;
	res = ow.alarm_poll();
	EXPECT_EQ(res, 0);

	// due: elapsed >= cache.poll (1s); runs alarmHandler() per bus and
	// resets its own timer, so the very next call is "not due" again
	usleep(1100 * 1000);
	res = ow.alarm_poll();
	EXPECT_GE(res, 0);
	res = ow.alarm_poll();
	EXPECT_EQ(res, 0);

	swHdl.mode = saved_mode;
}

TEST_F(DevTest, BasePollPassthrough)
{
	// the timing is decided by poll_check() alone (poll() is only ever
	// called once poll_check() has just returned 1, so the base poll()
	// has nothing left to check)
	ow.update_device(0, "29.0300FDFF6677F9");
	ow.update_data();
	ow.begin();
	OwDev* dev = ow.find(0, 3, 0x29);
	ASSERT_NE(dev, nullptr);

	EXPECT_EQ(dev->poll_check(), -1); // no interval set yet

	// the trailing ROM byte is a CRC that OwDev::update() recomputes on
	// load, so the path actually served by FUSE isn't the literal
	// string above; use the device's corrected rom for the path
	std::string path = "/" + dev->rom + "/poll";
	char buf[8] = "1";
	int res = fs_ops.write(path.c_str(), buf, 1, 0, nullptr);
	EXPECT_GT(res, 0);
	// last_poll defaults to the clock epoch, so the very first check
	// after setting a nonzero interval is immediately due
	EXPECT_EQ(dev->poll_check(), 1);
	// a type with nothing to refresh on a timer keeps the base poll(),
	// which does nothing (ds2408 has its own, a register read)
	Ard_i2c ard;
	EXPECT_EQ(static_cast<OwDev&>(ard).poll(), 1);
	EXPECT_EQ(dev->poll_check(), 0); // timer was reset by the check above
	usleep(1100 * 1000);
	EXPECT_EQ(dev->poll_check(), 1); // due again
}

// The adaptive polling of the ds1820 by the readings alone (the test
// build reads a fixed temperature from the bus)
TEST_F(DevTest, Ds1820FastPolling)
{
	ds1820 dev("28.0501FAFE6677A0");

	dev.poll_interval = 60;
	EXPECT_EQ(dev.interval_ms(), 60000);
	// the first reading has nothing to compare with
	dev.poll_adapt(21.0f);
	EXPECT_FALSE(dev.fast);
	// within DS1820_FAST_DELTA (0.2 K) of the one before
	dev.poll_adapt(21.1f);
	EXPECT_FALSE(dev.fast);
	dev.poll_adapt(21.25f);
	EXPECT_FALSE(dev.fast);
	// window open: 0.3 K off the reading before, 60 s / 5
	dev.poll_adapt(20.95f);
	EXPECT_TRUE(dev.fast);
	EXPECT_EQ(dev.interval_ms(), 12000);
	// still falling: the settling starts over each time
	dev.poll_adapt(20.6f);
	dev.poll_adapt(20.3f);
	EXPECT_TRUE(dev.fast);
	EXPECT_EQ(dev.settled, 0);
	// DS1820_FAST_SETTLED (3) readings within 0.2 K of 20.3
	dev.poll_adapt(20.2f);
	dev.poll_adapt(20.45f);
	EXPECT_TRUE(dev.fast);
	EXPECT_EQ(dev.settled, 2);
	dev.poll_adapt(20.3f);
	EXPECT_FALSE(dev.fast);
	EXPECT_EQ(dev.interval_ms(), 60000);
	// and again from there on
	dev.poll_adapt(19.0f);
	EXPECT_TRUE(dev.fast);

	// never below the 1 s of the poll loop, too short for two steps
	dev.poll_interval = 3;
	EXPECT_EQ(dev.interval_ms(), 1000);
	EXPECT_EQ(dev.poll_ms(), 1000);
	dev.poll_interval = 60;

	// a factor of 1 or a delta of 0: no fast polling
	dev.fast_factor = 1;
	dev.poll_adapt(19.0f);
	EXPECT_FALSE(dev.fast);
	dev.poll_adapt(25.0f);
	EXPECT_FALSE(dev.fast);
	EXPECT_EQ(dev.interval_ms(), 60000);
	dev.fast_factor = 4;
	dev.fast_delta = 0;
	dev.poll_adapt(15.0f);
	EXPECT_FALSE(dev.fast);
	// configured: 1 K, 60 s / 4
	dev.fast_delta = 1.0f;
	dev.poll_adapt(15.9f);
	EXPECT_FALSE(dev.fast);
	dev.poll_adapt(17.0f);
	EXPECT_TRUE(dev.fast);
	EXPECT_EQ(dev.interval_ms(), 15000);
}

TEST_F(DevTest, Ds1820FastPollingJson)
{
	ds1820 dev("28.0501FAFE6677A0");

	// the defaults are saved
	json j = dev.to_json();
	EXPECT_FLOAT_EQ(j.at("fast_delta").get<float>(), DS1820_FAST_DELTA);
	EXPECT_EQ(j.at("fast_factor").get<int>(), DS1820_FAST_FACTOR);

	// and loaded, an older config without them keeps the defaults
	j["fast_delta"] = 0.5;
	j["fast_factor"] = 3;
	j["poll"] = 30;
	auto loaded = make_device_from_json(j);
	json back = loaded->to_json();
	EXPECT_FLOAT_EQ(back.at("fast_delta").get<float>(), 0.5f);
	EXPECT_EQ(back.at("fast_factor").get<int>(), 3);
	EXPECT_EQ(back.at("poll").get<int>(), 30);
	j.erase("fast_delta");
	j.erase("fast_factor");
	back = make_device_from_json(j)->to_json();
	EXPECT_FLOAT_EQ(back.at("fast_delta").get<float>(), DS1820_FAST_DELTA);
	EXPECT_EQ(back.at("fast_factor").get<int>(), DS1820_FAST_FACTOR);
}

// poll() in two steps: the conversion is started when the interval is
// due and read DS1820_CONV_MS later, one reading per interval
TEST_F(DevTest, Ds1820PollConvertThenRead)
{
	ow.update_device(0, "28.0501FAFE6677A0");
	ow.update_data();
	ow.begin();
	ds1820* dev = (ds1820*)ow.find(0, 5, 0x28);
	ASSERT_NE(dev, nullptr);
	dev->poll_interval = 60;

	EXPECT_FALSE(dev->converting);
	EXPECT_EQ(dev->poll_ms(), 59000);
	// convert, nothing read yet
	dev->poll();
	EXPECT_TRUE(dev->converting);
	EXPECT_FALSE(dev->temp_ok);
	EXPECT_FALSE(dev->last_temp.has_value());
	EXPECT_EQ(dev->poll_ms(), DS1820_CONV_MS);
	// read
	dev->poll();
	EXPECT_FALSE(dev->converting);
	EXPECT_TRUE(dev->temp_ok);
	ASSERT_TRUE(dev->last_temp.has_value());
	EXPECT_FLOAT_EQ(*dev->last_temp, dev->temp);
	EXPECT_EQ(dev->poll_ms(), 59000);
	// fast: 12 s per reading
	dev->fast = true;
	EXPECT_EQ(dev->poll_ms(), 11000);
	dev->poll();
	EXPECT_EQ(dev->poll_ms(), DS1820_CONV_MS);
	dev->fast = false;
	dev->poll();
	EXPECT_EQ(dev->poll_ms(), 59000);

	// too short for two steps: converted and read at once
	dev->poll_interval = 1;
	dev->temp_ok = false;
	dev->poll();
	EXPECT_FALSE(dev->converting);
	EXPECT_TRUE(dev->temp_ok);
	EXPECT_EQ(dev->poll_ms(), 1000);

	// through the poll loop: due, convert, read 1 s later
	dev->poll_interval = 2;
	dev->last_poll = {};
	EXPECT_EQ(dev->poll_check(), 1);
	dev->poll();
	EXPECT_TRUE(dev->converting);
	EXPECT_EQ(dev->poll_check(), 0);
	EXPECT_GT(dev->poll_next(), 900);
	usleep(1100 * 1000);
	EXPECT_EQ(dev->poll_check(), 1);
	dev->poll();
	EXPECT_FALSE(dev->converting);
}

/* An alarm reads the last conversion and starts none: a conversion
   started by it would change the value, raise the next alarm and poll
   the device outside its interval. */
TEST_F(DevTest, Ds1820AlarmReadsOnly)
{
	ow.update_device(0, "28.0601F9FE6677D5");
	ow.update_data();
	ow.begin();
	ds1820* dev = (ds1820*)ow.find(0, 6, 0x28);
	ASSERT_NE(dev, nullptr);
	dev->poll_interval = 60;
	dev->last_poll = HrClock::now();

	// idle: read, nothing converting, the interval untouched
	EXPECT_EQ(dev->alarm_poll(), 1);
	EXPECT_FALSE(dev->converting);
	EXPECT_TRUE(dev->temp_ok);
	ASSERT_TRUE(dev->last_temp.has_value());
	EXPECT_EQ(dev->poll_check(), 0);
	EXPECT_GT(dev->poll_next(), 58000);
	// again and again: still no conversion
	dev->alarm_poll();
	dev->alarm_poll();
	EXPECT_FALSE(dev->converting);
	EXPECT_EQ(dev->poll_check(), 0);

	// while converting: read, the interval's read still comes
	dev->poll();
	EXPECT_TRUE(dev->converting);
	dev->alarm_poll();
	EXPECT_TRUE(dev->converting);
	dev->poll();
	EXPECT_FALSE(dev->converting);

	// through the alarm handling of the bus
	swHdl.begin(&ds);
	dev->temp_ok = false;
	EXPECT_TRUE(swHdl.dev_alarm(0, dev->addr));
	EXPECT_TRUE(dev->temp_ok);
	EXPECT_FALSE(dev->converting);
}

/* A scratchpad with a wrong CRC is dropped (the value and the adaptive
   polling untouched), a new cycle follows 1 s later, DS1820_RETRIES
   times at most, then the interval again. */
TEST_F(DevTest, Ds1820CrcRetry)
{
	ow.update_device(0, "28.0801F7FE6677E3");
	ow.update_data();
	ow.begin();
	ds1820* dev = (ds1820*)ow.find(0, 8, 0x28);
	ASSERT_NE(dev, nullptr);
	dev->poll_interval = 60;
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// a good cycle first
	dev->poll();
	dev->poll();
	ASSERT_TRUE(dev->temp_ok);
	float good = dev->temp;
	EXPECT_EQ(dev->poll_ms(), 59000);

	// read with a bit error: dropped, the next cycle in 1 s
	dev->temp = 99.0f;
	dev->sim_crc_fail = 1;
	dev->poll();
	dev->poll();
	EXPECT_FALSE(dev->temp_ok);
	EXPECT_FLOAT_EQ(dev->temp, 99.0f);
	EXPECT_EQ(dev->retries, 1);
	EXPECT_EQ(dev->poll_ms(), DS1820_RETRY_MS);
	EXPECT_TRUE(logger.warnings().last.find("scratchpad CRC wrong") != std::string::npos)
		<< logger.warnings().last;
	// the retry: convert, read 1 s later, good: the interval again
	dev->poll();
	EXPECT_TRUE(dev->converting);
	EXPECT_EQ(dev->poll_ms(), DS1820_CONV_MS);
	dev->poll();
	EXPECT_TRUE(dev->temp_ok);
	EXPECT_FLOAT_EQ(dev->temp, good);
	EXPECT_EQ(dev->retries, 0);
	EXPECT_EQ(dev->poll_ms(), 59000);

	// failing on: DS1820_RETRIES cycles 1 s apart, then the interval
	dev->sim_crc_fail = 1 + DS1820_RETRIES;
	for (int i = 0; i < DS1820_RETRIES; i++) {
		dev->poll();
		dev->poll();
		EXPECT_EQ(dev->poll_ms(), DS1820_RETRY_MS) << i;
	}
	dev->poll();
	dev->poll();
	EXPECT_FALSE(dev->temp_ok);
	EXPECT_EQ(dev->retries, 0);
	EXPECT_EQ(dev->poll_ms(), 59000);
	// a bad reading does not count for the adaptive polling
	EXPECT_FALSE(dev->fast);

	// interval below 2 s: convert and read at once, the retry as well
	dev->poll_interval = 1;
	dev->sim_crc_fail = 1;
	dev->poll();
	EXPECT_EQ(dev->retries, 1);
	EXPECT_EQ(dev->poll_ms(), 1000);
	dev->poll();
	EXPECT_EQ(dev->retries, 0);
	logger.set_level(lvl);
}

TEST_F(DevTest, Ds2408SoftBeginSkipsRegisterRead)
{
	// bus chosen to stay clear of the "channel 2 reserved" convention
	// used by DevTest.ds2482_log_dump, and an id byte not used by any
	// other ds2408 ROM elsewhere in this suite
	ow.update_device(3, "29.1200FDFF6677F8");
	ow.update_data();
	OwDev* dev = ow.find(3, 0x12, 0x29);
	ASSERT_NE(dev, nullptr);

	// update_device() only calls init(), never begin(); poison a
	// register byte first so we can tell whether begin() actually
	// triggered a hardware register read - reg_read() unconditionally
	// zeroes data[STAT] the moment it runs, regardless of build config
	// (see ds2408::reg_read())
	((ds2408*)dev)->data[STAT] = 0xAB;
	ow.begin(true); // soft start: must NOT read registers
	EXPECT_EQ(((ds2408*)dev)->data[STAT], 0xAB);
}

TEST_F(DevTest, Ds2408NonSoftBeginReadsRegisters)
{
	ow.update_device(3, "29.1300FDFF6677F8");
	ow.update_data();
	OwDev* dev = ow.find(3, 0x13, 0x29);
	ASSERT_NE(dev, nullptr);

	((ds2408*)dev)->data[STAT] = 0xAB;
	ow.begin(false); // normal (non-soft) start: must read registers
	EXPECT_EQ(((ds2408*)dev)->data[STAT], 0x00);
}

/* the saved traces in dir */
static std::vector<std::filesystem::path> vcd_files(const std::filesystem::path& dir)
{
	std::vector<std::filesystem::path> out;
	for (const auto& e : std::filesystem::directory_iterator(dir)) {
		std::string n = e.path().filename().string();
		if (n.starts_with("1wire-") && n.ends_with(".vcd"))
			out.push_back(e.path());
	}
	std::sort(out.begin(), out.end());
	return out;
}

TEST_F(DevTest, LogSave)
{
	namespace fs = std::filesystem;
	fs::path dir = fs::temp_directory_path() / std::format("in10dfs-vcd-{}", getpid());
	fs::remove_all(dir);
	std::string old_dir = ow.get_log_dir();

	// created when missing, named by the time, a VCD trace
	ow.set_log_dir((dir / "sub").string());
	ds.log_event('1', 0);
	std::string f = ow.log_save();
	ASSERT_FALSE(f.empty());
	EXPECT_TRUE(fs::exists(f));
	EXPECT_EQ(fs::path(f).parent_path(), dir / "sub");
	std::ifstream in(f);
	std::string first;
	std::getline(in, first);
	EXPECT_EQ(first, "$date");
	EXPECT_EQ(fs::path(f).filename().string().size(), std::string("1wire-20261011-081203.vcd").size());

	// not forced: not again within a minute
	EXPECT_TRUE(ow.log_save(false).empty());
	// fs trigger: forced
	EXPECT_EQ(fs_ops.open("/settings/vcd_save", nullptr), 0);
	EXPECT_EQ(fs_ops.write("/settings/vcd_save", "1\n", 2, 0, nullptr), 2);

	// only the newest 20 are kept
	for (int i = 0; i < 25; i++)
		std::ofstream(dir / "sub" / std::format("1wire-20000101-0000{:02}.vcd", i)) << "x";
	f = ow.log_save();
	ASSERT_FALSE(f.empty());
	auto files = vcd_files(dir / "sub");
	EXPECT_EQ(files.size(), 20u);
	EXPECT_EQ(files.back(), fs::path(f));
	EXPECT_EQ(files.front().filename(), "1wire-20000101-000006.vcd");

	// a log dir that cannot be made: $HOME instead
	const char* home = std::getenv("HOME");
	std::string old_home = home ? home : "";
	fs::create_directories(dir / "home");
	setenv("HOME", (dir / "home").c_str(), 1);
	ow.set_log_dir("/proc/in10dfs-not-here");
	f = ow.log_save();
	EXPECT_EQ(fs::path(f).parent_path(), dir / "home");
	// neither the log dir nor $HOME can be written: nothing saved, and
	// settings/vcd_save reports it
	setenv("HOME", "/proc", 1);
	EXPECT_TRUE(ow.log_save().empty());
	EXPECT_EQ(fs_ops.write("/settings/vcd_save", "1", 1, 0, nullptr), -EIO);
	unsetenv("HOME");
	EXPECT_TRUE(ow.log_save().empty());

	// the file cannot be written: a directory in its place, for this
	// second and the next ones in case the clock moves on meanwhile
	ow.set_log_dir((dir / "busy").string());
	time_t now = ::time(nullptr);
	for (int i = 0; i < 3; i++) {
		time_t t = now + i;
		struct tm tm;
		char name[64];
		localtime_r(&t, &tm);
		strftime(name, sizeof(name), "1wire-%Y%m%d-%H%M%S.vcd", &tm);
		fs::create_directories(dir / "busy" / name);
	}
	EXPECT_TRUE(ow.log_save().empty());

	if (home)
		setenv("HOME", old_home.c_str(), 1);
	ow.set_log_dir(old_dir);
	fs::remove_all(dir);
}

TEST_F(DevTest, RomCanonical)
{
	// the dot, upper case, the CRC computed: given, missing or wrong
	EXPECT_EQ(OwDev::canonical_rom("29.0200FDFF6677F8"), "29.0200FDFF6677F8");
	EXPECT_EQ(OwDev::canonical_rom("290200FDFF6677F8"), "29.0200FDFF6677F8");
	EXPECT_EQ(OwDev::canonical_rom("29.0200fdff6677f8"), "29.0200FDFF6677F8");
	EXPECT_EQ(OwDev::canonical_rom("29.0200FDFF6677"), "29.0200FDFF6677F8");
	EXPECT_EQ(OwDev::canonical_rom("29.1500FDFF6677F8"), "29.1500FDFF667726");
	// too short: no exception, the missing bytes are zero
	EXPECT_NO_THROW(OwDev::canonical_rom("29.02"));
	EXPECT_EQ(OwDev::canonical_rom("29.02").substr(0, 15), "29.020000000000");
	uint8_t a[8];
	OwDev::canonical_rom("28.0501FAFE6677", a);
	EXPECT_EQ(a[0], 0x28);
	EXPECT_EQ(a[6], 0x77);
	EXPECT_EQ(a[7], 0xA0);
}

TEST_F(DevTest, RomWrongCrc)
{
	char buf[16] = {};
	size_t n = cache.devices.size();

	// a wrong CRC is corrected, the device is known by the right one
	ow.update_device(3, "29.1500FDFF6677F8");
	ASSERT_EQ(cache.devices.size(), n + 1);
	OwDev* dev = ow.find("29.1500FDFF667726");
	ASSERT_NE(dev, nullptr);
	EXPECT_EQ(dev->rom, "29.1500FDFF667726");
	EXPECT_EQ(ow.find("29.1500FDFF6677F8"), nullptr);

	// found again, with the wrong CRC as well as the right one, lower
	// case and without: no second device
	ow.update_device(3, "29.1500FDFF6677F8");
	ow.update_device(3, "29.1500FDFF667726");
	ow.update_device(3, "29.1500fdff667726");
	ow.update_device(3, "29.1500FDFF6677");
	EXPECT_EQ(cache.devices.size(), n + 1);

	// the file system knows it by the right one only
	ow.update_data();
	ow.begin();
	EXPECT_EQ(fs_ops.read("/29.1500FDFF667726/watchdog", buf, sizeof(buf), 0, nullptr), 1);
	EXPECT_EQ(fs_ops.read("/29.1500FDFF6677F8/watchdog", buf, sizeof(buf), 0, nullptr), -ENOENT);
}

TEST_F(DevTest, ds2482)
{
	uint16_t crc = ds.crc16((const uint8_t*)"123456789", 9, 0);
	ds.check_crc16((const uint8_t*)"123456789", 9, (const uint8_t*)"\xB8\x66", 0);
	// printout for value
	//logger.error(std::format("crc: {}", crc));
	EXPECT_EQ(crc, 47933);

	// dormant / simulation-only entry points that no device driver ever
	// reaches through its normal fs_read/fs_write path
	ds.resetDev();
	EXPECT_TRUE(ds.configureDev(0x01));
	ds.target_search(0x29);
	uint8_t adr[8] = {0};
	// simulated (USE_I2C off) search() always reports "no more devices"
	// right after issuing reset+write, never entering the real bit walk
	EXPECT_FALSE(ds.search(adr, true));
}

TEST_F(DevTest, ds2482_log_dump)
{
	// no buffer / zero size guard
	EXPECT_EQ(ds.log_dump(nullptr, 0), 0);
	EXPECT_EQ(ds.log_dump(nullptr, 16), 0);

	// buffer too small for even the first header line: exercises the
	// truncation branch inside the append_to_buf lambda
	char tiny[4];
	EXPECT_GT(ds.log_dump(tiny, sizeof(tiny)), 0);

	// channel 2 is never selected by any device added elsewhere in this
	// suite (they all live on bus 0/1), so its VCD identifier ('d') is
	// otherwise never exercised.
	// Sized generously (not just to fit this one entry): by the time
	// this test runs, every earlier test in the whole binary has been
	// pushing entries into the same global, ring-buffer-backed log, and
	// log_dump() writes oldest-first, so a buffer only sized for this
	// one entry would get truncated by everything logged before it.
	ds.selectChannel(2);
	ds.reset();
	std::vector<char> buf(256 * 1024);
	int n = ds.log_dump(buf.data(), buf.size());
	ASSERT_GT(n, 0);
	EXPECT_NE(std::string(buf.data(), n).find(" d\n"), std::string::npos);
}

TEST_F(DevTest, ds2450)
{
	// boundary/API-only checks on a standalone (not bus-bound) instance
	ds2450 raw;
	EXPECT_EQ(raw.adc_read(5, 0), -1);       // out-of-range channel
	EXPECT_FLOAT_EQ(raw.adc_get(0), 0.0f);
	EXPECT_FLOAT_EQ(raw.adc_get(1), 0.0f);
	EXPECT_FLOAT_EQ(raw.adc_get(2), 0.0f);
	EXPECT_FLOAT_EQ(raw.adc_get(3), 0.0f);
	EXPECT_FLOAT_EQ(raw.adc_get(9), -1.0f);  // out-of-range channel

	ow.update_device(0, "20.0300F8FE6677F5");
	ow.update_data();
	ow.begin();
	// the trailing ROM byte is a CRC that OwDev::update() recomputes on
	// load, so the path actually served by FUSE isn't the literal string
	// above; look the device up and use its corrected rom for paths
	ds2450* dev = (ds2450*)ow.find(0, 3, 0x20);
	ASSERT_NE(dev, nullptr);
	std::string base = "/" + dev->rom;
	char buf2[32];
	int res;

	// buffer too small for a "x.xx" voltage reading
	res = fs_ops.read((base + "/volt.A").c_str(), buf2, 3, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);

	// path not handled by ds2450 itself falls back to the base OwDev
	// read/write implementation
	res = fs_ops.write((base + "/name").c_str(), (char*)"adc", 4, 0, nullptr);
	EXPECT_GT(res, 0);
	res = fs_ops.read((base + "/name").c_str(), buf2, 32, 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_STREQ(buf2, "adc");

	// uncached is accessing the device
	ow.begin();
	// drive the device-level polling: no interval set yet -> poll_check()
	// reports "no polling" (-1), so poll() is never called
	EXPECT_EQ(dev->poll_check(), -1);

	// set a 1s interval and let it elapse so poll_check() reports 1,
	// driving ds2450::poll()'s own ADC-read branch
	res = fs_ops.write((base + "/poll").c_str(), (char*)"1", 1, 0, nullptr);
	EXPECT_GT(res, 0);
	usleep(1100 * 1000);
	EXPECT_EQ(dev->poll_check(), 1);
	EXPECT_EQ(dev->poll(), 1);

	// cached read (flag 2), only reachable by calling adc_read()
	// directly since fs_read_volt() never passes it through; dat[]
	// was just populated by the poll() above
	EXPECT_EQ(dev->adc_read(0, 2), 0);

	// convert and read both end with a bus reset, so no slave is left
	// waiting for more slots (the owSlave emulation hangs on that):
	// the trace ends with the reset (state '0') on the device's bus
	auto trace_ends_with_reset = [&]() {
		std::vector<char> vcd(DS2482::log_size());
		int n = ds.log_dump(vcd.data(), vcd.size());
		std::string t(vcd.data(), n > 0 ? n : 0);
		return t.ends_with("b00110000 a\nb00000000 b\n");
	};
	EXPECT_EQ(dev->adc_read(0, 0), 0);
	EXPECT_TRUE(trace_ends_with_reset());
	EXPECT_EQ(dev->adc_read(0, 1), 0);
	EXPECT_TRUE(trace_ends_with_reset());
}

// every other config-loading test in this suite uses a ds2408-only
// fixture (test/plugin.json); this drives make_device_from_json()'s
// other three device types, only reachable by actually loading them
// from a config file rather than the in-memory update_device() path
TEST_F(DevTest, LoadAllDeviceTypesFromJson)
{
	const char* path = "test_all_device_types.json";
	std::ofstream(path) << R"({
		"version": 1,
		"bus_count": 4,
		"mode": 0,
		"busses": [
			{"id": 0, "dev_count": 0}, {"id": 1, "dev_count": 0},
			{"id": 2, "dev_count": 0}, {"id": 3, "dev_count": 0}
		],
		"devices": [
			{"type": "ds2408", "bus": 0, "rom": "29.0400FDFF6677FA", "id": 0, "name": ""},
			{"type": "ds1820", "bus": 0, "rom": "28.0501FAFE6677A0", "id": 0, "name": ""},
			{"type": "ds2450", "bus": 0, "rom": "20.0300F8FE6677F5", "id": 0, "name": ""},
			{"type": "ard_i2c", "bus": 0, "rom": "AD.0900F8FF6677E2", "id": 0, "name": ""}
		]
	})";

	// note: deliberately NOT reusing 29.0200FDFF6677F8 (rom_code
	// 0x290200FDFF6677F8) here - the "example" test plugin's action()
	// hardcodes that exact rom_code and calls pio_set(1) on whatever
	// device holds it whenever plugins.action(ACT_INITIALIZED) fires,
	// which ow.load() does at the end of every call
	ow.init();
	ow.load(path);
	ow.begin();

	EXPECT_NE(ow.find(0, 4, 0x29), nullptr);
	EXPECT_NE(ow.find(0, 5, 0x28), nullptr);
	EXPECT_NE(ow.find(0, 3, 0x20), nullptr);
	EXPECT_NE(ow.find(0, 9, 0xAD), nullptr);
	std::remove(path);
}

TEST_F(DevTest, LoadUnknownDeviceTypeThrows)
{
	const char* path = "test_unknown_device_type.json";
	std::ofstream(path) << R"({
		"version": 1,
		"bus_count": 4,
		"mode": 0,
		"busses": [
			{"id": 0, "dev_count": 0}, {"id": 1, "dev_count": 0},
			{"id": 2, "dev_count": 0}, {"id": 3, "dev_count": 0}
		],
		"devices": [
			{"type": "not_a_real_device", "bus": 0, "rom": "29.0200FDFF6677F8", "id": 0, "name": ""}
		]
	})";

	EXPECT_THROW(ow.load(path), std::runtime_error);
	std::remove(path);
}
/* the temperature event lines: at most every 15 minutes, when moved by
   0.2 degrees, else hourly */
TEST_F(DevTest, Ds1820TempEvent)
{
	ow.update_device(0, "28.0801F7FE6677E3");
	ow.update_data();
	ds1820* dev = (ds1820*)ow.find(0, 8, 0x28);
	ASSERT_NE(dev, nullptr);
	dev->name = "Office";
	dev->ev_temp.reset();
	auto t0 = HrClock::now();
	auto at = [&](int secs, float temp) {
		dev->temp = temp;
		testing::internal::CaptureStdout();
		dev->temp_event(t0 + std::chrono::seconds(secs));
		return testing::internal::GetCapturedStdout();
	};
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::EVENT);

	EXPECT_EQ(at(0, 21.0f), "<5>temp dev=Office val=21.00\n");
	// too soon, however much it moved
	EXPECT_EQ(at(600, 25.0f), "");
	// due, but moved too little
	EXPECT_EQ(at(900, 21.1f), "");
	// due and moved
	EXPECT_EQ(at(1000, 21.3f), "<5>temp dev=Office val=21.30\n");
	// unchanged: after an hour anyway
	EXPECT_EQ(at(1000 + 3599, 21.3f), "");
	EXPECT_EQ(at(1000 + 3600, 21.3f), "<5>temp dev=Office val=21.30\n");

	logger.set_level(lvl);
	dev->name = "";
}

/* open window detection, replaying the living room on 2026-12-11
   (airing at about 18:27, closed about 18:33) */
TEST_F(DevTest, Ds1820Window)
{
	ds1820 dev("28.0701F8FE6677C9");
	dev.name = "wohnzimmer";
	dev.room = "wohnzimmer";
	auto t0 = HrClock::now();
	// seconds after 18:00, temperature, humidity
	auto at = [&](int secs, float temp, int hum) {
		testing::internal::CaptureStdout();
		dev.window_check(temp, hum, t0 + std::chrono::seconds(secs));
		return testing::internal::GetCapturedStdout();
	};
	auto hm = [](int h, int m, int s) { return (h - 18) * 3600 + m * 60 + s; };
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::EVENT);

	EXPECT_EQ(at(hm(18, 2, 47), 21.1875f, 49), "");
	EXPECT_EQ(at(hm(18, 10, 47), 21.25f, 49), "");
	EXPECT_EQ(at(hm(18, 14, 47), 21.1875f, 50), "");
	EXPECT_EQ(at(hm(18, 22, 47), 21.25f, 50), "");
	EXPECT_EQ(at(hm(18, 26, 47), 21.1875f, 47), "");
	// the drop: not yet, the next reading has to agree
	EXPECT_EQ(at(hm(18, 30, 47), 20.1875f, 33), "");
	EXPECT_FALSE(dev.window_get());
	EXPECT_EQ(at(hm(18, 31, 35), 20.125f, 36),
		"<5>window room=wohnzimmer dev=wohnzimmer open=1 drop=1.12 hum=50>33\n");
	EXPECT_TRUE(dev.window_get());
	EXPECT_EQ(at(hm(18, 32, 23), 20.0625f, 37), "");
	EXPECT_EQ(at(hm(18, 33, 11), 20.125f, 37), "");
	// rose twice after the lowest: closed
	EXPECT_EQ(at(hm(18, 37, 11), 20.25f, 40),
		"<5>window room=wohnzimmer dev=wohnzimmer open=0 minutes=5\n");
	EXPECT_FALSE(dev.window_get());
	// warming up again: nothing
	EXPECT_EQ(at(hm(18, 41, 11), 20.375f, 42), "");
	EXPECT_EQ(at(hm(19, 29, 11), 21.0625f, 45), "");

	// the office, polled every 6 min: the highest is 8 min old when the
	// fall shows, it began with the next reading (2026-12-21 17:23)
	ds1820 office("28.0500FAFF6677C6");
	office.name = "Büro";
	office.room = "buero";
	auto off = [&](int secs, float temp, int hum) {
		testing::internal::CaptureStdout();
		office.window_check(temp, hum, t0 + std::chrono::seconds(secs));
		return testing::internal::GetCapturedStdout();
	};
	std::string o;
	o += off(hm(17, 15, 18), 20.6875f, 62);
	o += off(hm(17, 17, 52), 20.75f, 61);
	o += off(hm(17, 23, 22), 20.6875f, 55);
	o += off(hm(17, 23, 52), 20.625f, 55);
	o += off(hm(17, 24, 13), 20.5625f, 54);
	o += off(hm(17, 24, 33), 20.5f, 53);
	o += off(hm(17, 25, 4), 20.4375f, 53);
	o += off(hm(17, 25, 24), 20.375f, 52);
	EXPECT_EQ(o, "");
	EXPECT_EQ(off(hm(17, 25, 55), 20.3125f, 52), "");
	EXPECT_EQ(off(hm(17, 26, 16), 20.25f, 52),
		"<5>window room=buero dev=Büro open=1 drop=0.50 hum=61>52\n");
	EXPECT_TRUE(office.window_get());

	// a heating that is off: slow, 0.3 K an hour
	int t = hm(20, 0, 0);
	std::string out;
	for (int i = 0; i < 30; i++)
		out += at(t + i * 240, 21.0f - i * 0.005f, 45);
	EXPECT_EQ(out, "");
	// one bad reading
	t += 30 * 240;
	EXPECT_EQ(at(t, 19.5f, 45), "");
	EXPECT_EQ(at(t + 240, 20.85f, 45), "");
	EXPECT_FALSE(dev.window_get());

	// without humidity (a real DS18B20): 0.5 K is not enough, 0.7 K is
	ds1820 plain("28.0501FAFE6677A0");
	plain.room = "buero";
	auto pat = [&](int secs, float temp) {
		testing::internal::CaptureStdout();
		plain.window_check(temp, -1, t0 + std::chrono::seconds(secs));
		return testing::internal::GetCapturedStdout();
	};
	pat(0, 20.0f);
	pat(240, 19.5f);
	pat(300, 19.5f);
	EXPECT_FALSE(plain.window_get());
	pat(1200, 20.0f);
	pat(1440, 19.3f);
	EXPECT_NE(pat(1500, 19.2f).find("open=1 drop=0.80"), std::string::npos);
	// still open after 30 minutes without a new low? no: closed after
	// 10 minutes flat
	EXPECT_NE(pat(1500 + 600, 19.2f).find("open=0"), std::string::npos);

	// open for long: falling on and on
	plain.win_hold = {};
	int s = 10000;
	pat(s, 20.0f);
	pat(s + 240, 19.2f);
	pat(s + 300, 19.1f);
	EXPECT_TRUE(plain.window_get());
	out.clear();
	for (int i = 1; i <= 8; i++)
		out += pat(s + 300 + i * 240, 19.1f - i * 0.1f);
	EXPECT_NE(out.find("open=1 long=1 minutes=32"), std::string::npos) << out;

	// switched off: closes, and detects nothing
	plain.window_drop = 0;
	EXPECT_NE(pat(s + 3000, 18.0f).find("open=0"), std::string::npos);
	pat(s + 9000, 20.0f);
	pat(s + 9240, 17.0f);
	pat(s + 9300, 17.0f);
	EXPECT_FALSE(plain.window_get());

	// the settings are saved and loaded
	json j = dev.to_json();
	EXPECT_FLOAT_EQ(j.at("window_drop").get<float>(), DS1820_WINDOW_DROP);
	j["window_drop"] = 0.8;
	j["window_hum"] = 5;
	j["window_span"] = 900;
	ds1820 loaded;
	loaded.from_json(j);
	EXPECT_FLOAT_EQ(loaded.window_drop, 0.8f);
	EXPECT_EQ(loaded.window_hum, 5);
	EXPECT_EQ(loaded.window_span, 900);

	logger.set_level(lvl);
}

// the humidity an owSlave sends in the scratchpad; a real DS18B20 has
// 0xff in that byte, which is no humidity
TEST_F(DevTest, Ds1820Humidity)
{
	ds1820 d("28.0501FAFE6677A0");
	int h = 0;

	d.hum = 45;
	EXPECT_FALSE(d.hum_get(h));     // no good reading yet
	d.temp_ok = true;
	EXPECT_TRUE(d.hum_get(h));
	EXPECT_EQ(h, 45);
	d.hum = 0xff;
	EXPECT_FALSE(d.hum_get(h));
}

// the power of the meter: from the last two impulses, but no more than
// one impulse (2 Wh) since the last one allows
TEST_F(DevTest, ArduinoMeter)
{
	Ard_i2c a("AD.0900F8FF6677E2");
	int w = -1, total = -1;

	a.power_total = 1234;
	EXPECT_FALSE(a.meter_get(w, total));   // no impulse yet
	EXPECT_EQ(total, 1234);
	a.power = 500;
	a.last_imp = HrClock::now() - std::chrono::seconds(1);
	EXPECT_TRUE(a.meter_get(w, total));
	EXPECT_EQ(w, 500);
	// 5 kW until 10 s ago, nothing since: at most 720 W now
	a.power = 5000;
	a.last_imp = HrClock::now() - std::chrono::seconds(10);
	EXPECT_TRUE(a.meter_get(w, total));
	EXPECT_EQ(w, 720);
	// an hour without an impulse: 2 W at most
	a.last_imp = HrClock::now() - std::chrono::hours(1);
	EXPECT_TRUE(a.meter_get(w, total));
	EXPECT_EQ(w, 2);
}
