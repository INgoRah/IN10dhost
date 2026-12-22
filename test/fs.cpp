#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <algorithm>
#include <array>
#include <vector>
#include <fstream>
#include <filesystem>
#include <unistd.h>
#include <fuse3/fuse.h>

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "main.h"
#include "fs.h"
#include "parse.h"
#include "ds2482.h"
#include "ow_devices.h"
#include "ds2408.h"
#include "ds1820.h"
#include "ds2450.h"
#include "ard_i2c.h"
#include "fs_table.h"
#include "plugins.h"
#include "version.h"
#include "switch_handler.h"
#include "fw_update.h"
#include "fw_fake.h"
#include <atomic>
#include <thread>

extern OwDevices ow;
extern DS2482 ds;
extern Plugins plugins;
extern SwitchHandler swHdl;
// defined in test/plugins.cpp
extern std::filesystem::path exec_path();
extern void fs_init(fuse_operations* fs_ops);

static struct fuse_operations fs_ops = {};


static int filler(void *buf, const char *name,
				const struct stat *stbuf, off_t off,
				enum fuse_fill_dir_flags flags)
{
	(void)buf;
	(void)name;
	(void)stbuf;
	(void)off;
	(void)flags;
	return 0;
}

class FsTest : public ::testing::Test {
protected:
	void SetUp() override {
		fs_init(&fs_ops);
		ow.init();
		ow.begin();
		// no plugins left over from other tests, see PluginsTest
		plugins.cleanup();
	}
};

// Test root directory attributes
TEST_F(FsTest, GetAttrRootReturnsDirectory) {
	char buf[1024];
	struct stat st;
	int res = fs_ops.getattr("/", &st, nullptr);

	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	res = fs_ops.readdir("/", buf, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, 0);
}

// Test path parsing for "bus.X" logic
TEST_F(FsTest, GetAttrBusDirReturnsDirectory) {
	int res;
	struct stat st;
	// Mock 1 bus available
	//EXPECT_CALL(ow, bus_count()).WillRepeatedly(testing::Return(1));
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();

	res = fs_ops.getattr("/bus.1", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	res = fs_ops.getattr("/bus.1/29.0701F8FE6677F4", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	res = fs_ops.open("/bus.1/29.0701F8FE6677F4/BYTE",  nullptr);
	EXPECT_EQ(res, 0);
	res = fs_ops.getattr("/bus.1/29.0701F8FE6677F4/BYTE", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(st.st_size, 3);
}

// Test device file attribute retrieval
TEST_F(FsTest, GetDS2408Devices) {
	char buf[1024];
	int res;
	struct stat st;
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// TODO: write cfg for pins with 0x21, 0x23, 0x10 and read dir
	res = fs_ops.readdir("/29.0701F8FE6677F4", buf, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, 0);

	res = fs_ops.getattr("/29.0701F8FE6677F4/BYTE", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(st.st_size, 3);
	//res = fs_ops.readdir("/29.0701F8FE6677F4/", &st, nullptr);
	//EXPECT_EQ(res, 0);
	res = fs_ops.getattr("/29.0701F8FE6677F4/", &st, nullptr);
	EXPECT_TRUE(S_ISDIR(st.st_mode));

}

TEST_F(FsTest, GetDS1820Devices) {
	char buf[1024];
	int res;
	struct stat st;

	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::VERBOSE);

	ow.update_device(1, "28.0501FAFE6677A0");
	ow.update_data();
	logger.verbose("data updated");
	res = fs_ops.readdir("/28.0501FAFE6677A0", buf, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, 0);
	res = fs_ops.open("/28.0501FAFE6677A0/temperature", nullptr);
	EXPECT_EQ(res, 0);
	res = fs_ops.getattr("/28.0501FAFE6677A0/temperature", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(st.st_size, 5);
	res = fs_ops.read("/28.0501FAFE6677A0/temperature", buf, 32, 0, nullptr);
	EXPECT_GE(res, 4);
	res = fs_ops.getattr("/28.0501FAFE6677A0/humidity", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(st.st_size, 4);
	res = fs_ops.read("/28.0501FAFE6677A0/humidity", buf, 32, 0, nullptr);
	EXPECT_GT(res, 0);
	res = fs_ops.getattr("/bus.1/28.0501FAFE6677A0/temperature", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	logger.error("read");
	// uncached is accessing the device
	ow.begin();
	res = fs_ops.read("/uncached/28.0501FAFE6677A0/temperature", buf, 32, 0, nullptr);
	// set log level back if changed by test
	logger.set_level(lvl);
#if 0
	EXPECT_EQ(res, 2);
	res = fs_ops.getattr("/28.0501FAFE6677A0/humidity", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(st.st_size, 4);
#endif
}

TEST_F(FsTest, DS1820SetAlarms) {
	// flag 2 ("set alarms and reset") is never reached through fs_read
	// (which only ever passes 0 or 1); exercised directly here
	ow.update_device(1, "28.0501FAFE6677A0");
	ow.update_data();
	ds1820* dev = (ds1820*)ow.find(1, 5, 0x28);
	ASSERT_NE(dev, nullptr);
	// temp_read() locks ds->mtx; ds is only assigned by begin(), which
	// update_device() deliberately skips (see its comment) - without
	// this, dev->ds is still nullptr and temp_read() segfaults
	ow.begin();
	EXPECT_EQ(dev->temp_read(2), 0);
}

TEST_F(FsTest, GetDS2450Devices) {
	char buf[1024];
	int res;
	struct stat st;

	ow.update_device(0, "20.0200F8FE66771E");
	ow.update_data();
	// the loop below reads "/uncached/...", which needs dev->ds; only
	// begin() assigns it, and update_device() deliberately doesn't call
	// it (see its comment)
	ow.begin();
	res = fs_ops.readdir("/20.0200F8FE66771E", buf, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, 0);
	for (char c = 'A'; c <= 'D'; c++) {
		string path = "/20.0200F8FE66771E/volt.";
		path += c;
		res = fs_ops.open(path.c_str(), nullptr);
		EXPECT_EQ(res, 0);
		res = fs_ops.getattr(path.c_str(), &st, nullptr);
		EXPECT_EQ(res, 0);
		EXPECT_TRUE(S_ISREG(st.st_mode));
		EXPECT_GE(st.st_size, 4);
		res = fs_ops.read(path.c_str(), buf, 32, 0, nullptr);
		EXPECT_GE(res, 4);
		path = "/uncached/20.0200F8FE66771E/volt.";
		path += c;
		res = fs_ops.read(path.c_str(), buf, 32, 0, nullptr);
		EXPECT_GE(res, 4);
	}
}

// Test device file attribute retrieval
TEST_F(FsTest, GetAttrDeviceFile) {
	int res;
	struct stat st;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();

	res = fs_ops.getattr("/29.0701F8FE6677F4/name", &st, nullptr);
	EXPECT_EQ(res, 0);
	res = fs_ops.getattr("/bus.1/29.0701F8FE6677F4/BYTE", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(st.st_size, 3);
	res = fs_ops.getattr("/bus.1/29.0701F8FE6677F4/", &st, nullptr);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
}

// Test "uncached" triggers search
TEST_F(FsTest, ReaddirUncachedTriggersSearch) {

	auto mock_filler = [](void* buf, const char* name, const struct stat* st,
						  off_t off, enum fuse_fill_dir_flags flags) {
		(void)buf; (void)name; (void)st; (void)off; (void)flags;
		return 0;
	};

	fs_ops.readdir("/uncached", nullptr, mock_filler, 0, nullptr, FUSE_READDIR_PLUS);
}

// Test "uncached" triggers search
TEST_F(FsTest, ReadAlarms)
{
	struct stat st;
	int res;

	res = fs_ops.getattr("/alarm", &st, nullptr);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	res = fs_ops.readdir("/alarm", nullptr, filler, 0, nullptr, FUSE_READDIR_PLUS);
	EXPECT_EQ(res, 0);
}

TEST_F(FsTest, DevDirs) {
	struct stat st;
	int res;
	char buf[128];

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();

	res = fs_ops.getattr("/29.0701F8FE6677F4/", &st, nullptr);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	res = fs_ops.read("/29.0701F8FE6677F4/", buf, 32, 0, nullptr);
	EXPECT_GE(res, 0);
	// name
	res = fs_ops.getattr("/29.0701F8FE6677F4/name", &st, nullptr);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	buf[0] = 't';
	buf[1] = 'e';
	buf[2] = '\0';
	res = fs_ops.write("/29.0701F8FE6677F4/name", buf, 3, 0, nullptr);
	res = fs_ops.read("/29.0701F8FE6677F4/name", buf, 32, 0, nullptr);
	EXPECT_STREQ(buf, "te");
	// cfg
	res = fs_ops.getattr("/29.0701F8FE6677F4/cfg", &st, nullptr);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	res = fs_ops.read("/29.0701F8FE6677F4/cfg", buf, 32, 0, nullptr);
	EXPECT_GE(res, 0);
	// uncached is accessing the device
	ow.begin();
	res = fs_ops.read("/uncached/29.0701F8FE6677F4/cfg", buf, 32, 0, nullptr);
	EXPECT_GE(res, 0);

	res = fs_ops.readdir("/29.0701F8FE6677F4/", buf, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_GE(res, 0);
	// todo check for PIO.0
	res = fs_ops.getattr("/29.0701F8FE6677F4/PIO.0", &st, nullptr);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_GE(res, 0);
	res = fs_ops.read("/29.0701F8FE6677F4/PIO.0", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 1);
	//EXPECT_STREQ(buf, "1");
	res = fs_ops.getattr("/29.0701F8FE6677F4/sensed.0", &st, nullptr);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	res = fs_ops.read("/29.0701F8FE6677F4/sensed.0", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 1);

	res = fs_ops.read("/29.0701F8FE6677F4/pin.0", buf, 32, 0, nullptr);
	EXPECT_GE(res, 0);
	res = fs_ops.read("/29.0701F8FE6677F4/latch.0", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 1);
	res = fs_ops.write("/29.0701F8FE6677F4/latch.0", buf, 3, 0, nullptr);
	EXPECT_GE(res, 0);
}

TEST_F(FsTest, DevPinDirs) {
	struct stat st;
	int res;
	char buf[128];

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();

	// pin dirs
	res = fs_ops.getattr("/29.0701F8FE6677F4/pin.0/name", &st, nullptr);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_GE(res, 0);
	buf[0] = 't';
	buf[1] = 'e';
	buf[2] = '\0';
	res = fs_ops.write("/29.0701F8FE6677F4/pin.0/name", buf, 3, 0, nullptr);
	res = fs_ops.read("/29.0701F8FE6677F4/pin.0/name", buf, 32, 0, nullptr);
	EXPECT_STREQ(buf, "te");

	res = fs_ops.getattr("/29.0701F8FE6677F4/pin.0", &st, nullptr);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	res = fs_ops.readdir("/29.0701F8FE6677F4/pin.0/", buf, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_GE(res, 0);

	res = fs_ops.getattr("/29.0701F8FE6677F4/pin.0/func", &st, nullptr);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_GE(res, 0);
	buf[0] = '3';
	buf[1] = '3';
	buf[2] = '\0';
	res = fs_ops.write("/29.0701F8FE6677F4/pin.0/func", buf, 3, 0, nullptr);
	res = fs_ops.getattr("/29.0701F8FE6677F4/pin.0/func", &st, nullptr);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_GE(res, 0);
	// check for input (no PIO)
	buf[0] = '1';
	buf[1] = '6';
	buf[2] = '\0';
	res = fs_ops.write("/29.0701F8FE6677F4/pin.0/func", buf, 3, 0, nullptr);
	res = fs_ops.getattr("/29.0701F8FE6677F4/pin.0/func", &st, nullptr);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_GE(res, 0);
	res = fs_ops.readdir("/29.0701F8FE6677F4/", buf, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_GE(res, 0);
	// todo check for PIO.0
	res = fs_ops.getattr("/29.0701F8FE6677F4/PIO.0", &st, nullptr);
	EXPECT_EQ(res, 0);
	res = fs_ops.read("/29.0701F8FE6677F4/PIO.0", buf, 2, 0, nullptr);
	//EXPECT_EQ(res, -1);

	// func reads back known pin functions by name, anything else as
	// hex. Written in decimal, see w_pin_func().
	const struct {
		const char* in;
		const char* out;
	} funcs[] = {
		{ "33", "OUT" },	// 0x21
		{ "35", "PWM" },	// 0x23
		{ "16", "BTN" },	// 0x10
		{ "17", "SW" },		// 0x11
		{ "5", "PASS" },	// 0x05
		{ "6", "INV" },		// 0x06
		{ "7", "INV_PU" },	// 0x07
		{ "2", "ACT_HIGH" },	// 0x02
		{ "34", "22" },		// 0x22, no name
		{ "171", "AB" },	// 0xAB, no name
		{ "0", "0" },
	};
	for (const auto& f : funcs) {
		for (int pin : { 0, 7 }) {
			std::string path = "/29.0701F8FE6677F4/pin." + std::to_string(pin) + "/func";
			res = fs_ops.write(path.c_str(), f.in, strlen(f.in) + 1, 0, nullptr);
			EXPECT_EQ(res, (int)strlen(f.in) + 1);
			buf[0] = '\0';
			res = fs_ops.read(path.c_str(), buf, 32, 0, nullptr);
			EXPECT_EQ(res, (int)strlen(f.out)) << path << " = " << f.in;
			EXPECT_STREQ(buf, f.out) << path << " = " << f.in;
		}
	}
	// pins are independent of each other
	fs_ops.write("/29.0701F8FE6677F4/pin.0/func", "33", 3, 0, nullptr);
	fs_ops.write("/29.0701F8FE6677F4/pin.1/func", "16", 3, 0, nullptr);
	fs_ops.read("/29.0701F8FE6677F4/pin.0/func", buf, 32, 0, nullptr);
	EXPECT_STREQ(buf, "OUT");
	fs_ops.read("/29.0701F8FE6677F4/pin.1/func", buf, 32, 0, nullptr);
	EXPECT_STREQ(buf, "BTN");
}

TEST_F(FsTest, WriteReadDev) {
	int res;
	char buf[128];

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();

	res = fs_ops.read("/29.0701F8FE6677F4/name", buf, 2, 0, nullptr);
	buf[0] = 'I';
	buf[1] = '\0';
	res = fs_ops.write("/29.0701F8FE6677F4/name", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 2);
	res = fs_ops.read("/29.0701F8FE6677F4/id", buf, 2, 0, nullptr);
	buf[0] = 'I';
	buf[1] = '\0';
	res = fs_ops.write("/29.0701F8FE6677F4/id", buf, 2, 0, nullptr);
	EXPECT_EQ(res, -1);
	buf[0] = '7';
	res = fs_ops.write("/29.0701F8FE6677F4/id", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 2);
	res = fs_ops.read("/29.0701F8FE6677F4/cfg", buf, 128, 0, nullptr);
	EXPECT_GE(res, 70);
	buf[0] = '3';
	buf[1] = '3';
	buf[2] = '\0';
	res = fs_ops.write("/29.0701F8FE6677F4/pin.0/func", buf, 3, 0, nullptr);
	res = fs_ops.write("/29.0701F8FE6677F4/pin.1/func", buf, 3, 0, nullptr);
	res = fs_ops.read("/29.0701F8FE6677F4/pin.0/func", buf, 32, 0, nullptr);
	EXPECT_EQ(res, 3);
	// interpret as hex
	EXPECT_STREQ(buf, "OUT");
}

TEST_F(FsTest, WriteReadDevPio) {
	//LogLevel lvl = logger.get_level();
	char buf[128];
	int res;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// the uncached BYTE read below needs dev->ds; only begin() assigns
	// it, and update_device() deliberately doesn't call it (see its
	// comment)
	ow.begin();

	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	// read all pios
	for (int i = 0; i < 8; i++) {
		std::string fpath = "/29.0701F8FE6677F4/pin." + std::to_string(i) + "/func";
		// set to output
		buf[0] = '3';
		buf[1] = '3';
		buf[2] = '\0';
		res = fs_ops.write(fpath.c_str(), buf, 3, 0, nullptr);

		dev->data[PIO_OUT] |= (0x1 << i);
		dev->data[PIO_LATCH] = 0x01;

		std::string path = "/29.0701F8FE6677F4/PIO." + std::to_string(i);
		res = fs_ops.read(path.c_str(), buf, 2, 0, nullptr);
		EXPECT_EQ(res, 1);
		// PIO is inverted: latch bit 1 reads as 0
		EXPECT_STREQ(buf, "0");
		dev->data[PIO_OUT] &= ~(0x1 << i);
		res = fs_ops.read(path.c_str(), buf, 2, 0, nullptr);
		EXPECT_EQ(res, 1);
		EXPECT_STREQ(buf, "1");
	}

	buf[0] = '3';
	buf[1] = '\0';
	res = fs_ops.write("/29.0701F8FE6677F4/BYTE", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 2);
	buf[0] = '\0';
	res = fs_ops.read("/29.0701F8FE6677F4/BYTE", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 1);
	EXPECT_EQ(buf[0], '3');
	res = fs_ops.read("/29.0701F8FE6677F4/PIO.1", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 1);
	EXPECT_EQ(buf[0], '0');

	buf[0] = '1';
	buf[1] = '\0';

	// byte = 0x1 -> PIO.0 = 0 (on), PIO.1 = 1 (off), PIO is inverted
	fs_ops.write("/29.0701F8FE6677F4/BYTE", buf, 2, 0, nullptr);
	fs_ops.read("/29.0701F8FE6677F4/PIO.0", buf, 2, 0, nullptr);
	EXPECT_EQ(buf[0], '0');
	fs_ops.read("/29.0701F8FE6677F4/PIO.1", buf, 2, 0, nullptr);
	EXPECT_EQ(buf[0], '1');
	// PIO.1 = 0 sets its latch bit (PIO.0 unchanged) -> byte = 0x3
	buf[0] = '0';
	fs_ops.write("/29.0701F8FE6677F4/PIO.1", buf, 2, 0, nullptr);
	res = fs_ops.read("/29.0701F8FE6677F4/BYTE", buf, 2, 0, nullptr);
	EXPECT_EQ(buf[0], '3');
	fs_ops.read("/29.0701F8FE6677F4/PIO.0", buf, 2, 0, nullptr);
	EXPECT_EQ(buf[0], '0');
	fs_ops.read("/29.0701F8FE6677F4/PIO.1", buf, 2, 0, nullptr);
	EXPECT_EQ(buf[0], '0');

	buf[0] = '1';
	fs_ops.write("/29.0701F8FE6677F4/PIO.0", buf, 2, 0, nullptr);
	res = fs_ops.read("/29.0701F8FE6677F4/BYTE", buf, 2, 0, nullptr);
	EXPECT_EQ(buf[0], '2');
	buf[0] = '1';
	fs_ops.write("/29.0701F8FE6677F4/PIO.1", buf, 2, 0, nullptr);
	res = fs_ops.read("/29.0701F8FE6677F4/BYTE", buf, 2, 0, nullptr);
	EXPECT_STREQ(buf, "0");
	dev->data[PIO_OUT] = 222;
	res = fs_ops.read("/uncached/29.0701F8FE6677F4/BYTE", buf, 3, 0, nullptr);
	EXPECT_STREQ(buf, "222");
}

// Standalone check of fs_table.h's alpha wildcard mapping (A -> 0,
// B -> 1, ...), decoupled from any real device: ds2450's own volt_a..
// volt_d are private with no test setter, and the simulated 1-Wire bus
// does not differentiate its canned response by channel, so neither
// can prove the letter-to-index mapping is actually correct end to
// end. This exercises fs_table::read()/write() directly against a
// throwaway table instead.
namespace {
struct AlphaProbe {
	int seen_idx[4] = { -1, -1, -1, -1 };
	int r_ch(char* buf, size_t, bool, int idx)
	{
		std::sprintf(buf, "%d", idx);
		return std::strlen(buf);
	}
	int w_ch(const char* buf, size_t size, int idx)
	{
		if (idx >= 0 && idx < 4)
			seen_idx[idx] = std::atoi(buf);
		return size;
	}
	static const FsEntry<AlphaProbe> table[];
	static const size_t n_table;
};
const FsEntry<AlphaProbe> AlphaProbe::table[] = {
	{ "ch.*", 2, 4, /* alpha */ true, nullptr, nullptr, &AlphaProbe::r_ch, &AlphaProbe::w_ch },
};
const size_t AlphaProbe::n_table = sizeof(AlphaProbe::table) / sizeof(AlphaProbe::table[0]);
}

TEST(FsTableAlpha, LettersMapToZeroBasedIndex) {
	AlphaProbe p;
	char buf[8];

	// A -> 0, B -> 1, C -> 2, D -> 3, and each stays independent of
	// the others - a wrong mapping (e.g. an off-by-one, or all four
	// letters aliasing to the same idx) would show up here
	const char* letters = "ABCD";
	for (int i = 0; i < 4; i++) {
		std::string path = std::string("ch.") + letters[i];
		int r = fs_table::read(p, AlphaProbe::table, AlphaProbe::n_table, path, buf, sizeof(buf), false);
		EXPECT_GE(r, 0);
		EXPECT_EQ(std::string(buf, r), std::to_string(i));
	}

	// and the same mapping applies to write()
	for (int i = 0; i < 4; i++) {
		std::string path = std::string("ch.") + letters[i];
		std::string val = std::to_string(100 + i);
		int r = fs_table::write(p, AlphaProbe::table, AlphaProbe::n_table, path, val.c_str(), val.size());
		EXPECT_GE(r, 0);
	}
	EXPECT_EQ(p.seen_idx[0], 100);
	EXPECT_EQ(p.seen_idx[1], 101);
	EXPECT_EQ(p.seen_idx[2], 102);
	EXPECT_EQ(p.seen_idx[3], 103);
}

TEST_F(FsTest, Ds2408PioVisibility) {
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);

	// pin 0 not yet configured as an output/input: PIO.0 and sensed.0
	// are reachable directly (fs_attr/fs_read never gate on cfg) but
	// must not appear in the directory listing
	dev->cfg[CFG_PIN_ID] = 0;
	seen.clear();
	fs_ops.readdir("/29.0701F8FE6677F4", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(std::find(seen.begin(), seen.end(), "PIO.0"), seen.end());
	EXPECT_EQ(std::find(seen.begin(), seen.end(), "sensed.0"), seen.end());
	struct stat st;
	EXPECT_EQ(fs_ops.getattr("/29.0701F8FE6677F4/PIO.0", &st, nullptr), 0);

	// configure pin 0 as an output: PIO.0 must now be listed, sensed.0
	// (an input-only concept) still must not
	dev->cfg[CFG_PIN_ID] = CFG_OUT_LOW;
	seen.clear();
	fs_ops.readdir("/29.0701F8FE6677F4", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_NE(std::find(seen.begin(), seen.end(), "PIO.0"), seen.end());
	EXPECT_EQ(std::find(seen.begin(), seen.end(), "sensed.0"), seen.end());

	// configure pin 0 as an input/button: sensed.0 now listed, PIO.0 not
	dev->cfg[CFG_PIN_ID] = CFG_BTN;
	seen.clear();
	fs_ops.readdir("/29.0701F8FE6677F4", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_NE(std::find(seen.begin(), seen.end(), "sensed.0"), seen.end());
	EXPECT_EQ(std::find(seen.begin(), seen.end(), "PIO.0"), seen.end());

	// latch.* and pin.* are unconditional regardless of cfg
	EXPECT_NE(std::find(seen.begin(), seen.end(), "latch.0"), seen.end());
	EXPECT_NE(std::find(seen.begin(), seen.end(), "pin.0"), seen.end());
}

TEST_F(FsTest, Ds2408PinInstanceDirLists) {
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();

	// browsing into a pin instance returns exactly its own children,
	// not the device's own top-level files mixed in
	fs_ops.readdir("/29.0701F8FE6677F4/pin.0", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	ASSERT_EQ(seen.size(), 4u);
	EXPECT_NE(std::find(seen.begin(), seen.end(), "name"), seen.end());
	EXPECT_NE(std::find(seen.begin(), seen.end(), "func"), seen.end());
	EXPECT_NE(std::find(seen.begin(), seen.end(), "role"), seen.end());
	EXPECT_NE(std::find(seen.begin(), seen.end(), "room"), seen.end());
}

TEST_F(FsTest, Ds2408WriteDoesNotCrossContaminate) {
	char buf[32];
	int res;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);

	// writing to a pin's "name" file must not fall through to the
	// device's own name field (both paths contain the substring "name")
	dev->name = "original";
	res = fs_ops.write("/29.0701F8FE6677F4/pin.0/name", (char*)"hijack", 6, 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_EQ(dev->name, "original");

	// writing to sensed.0 (a read-only sensor value) must not reset the
	// activity latches the way writing to latch.0 deliberately does
	dev->data[PIO_LATCH] = 0xAB;
	res = fs_ops.write("/29.0701F8FE6677F4/sensed.0", (char*)"1", 1, 0, nullptr);
	EXPECT_GE(res, 0);
	EXPECT_EQ(dev->data[PIO_LATCH], 0xAB);

	// read confirms buf untouched by the write-to-name call above
	res = fs_ops.read("/29.0701F8FE6677F4/name", buf, sizeof(buf), 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_STREQ(buf, "original");
}

TEST_F(FsTest, Ds2408Gaps) {
	int res;
	struct stat st;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// cfg_write() below needs dev->ds; only begin() assigns it, and
	// update_device() deliberately doesn't call it (see its comment)
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);

	// "latch.N" attribute is queried by getattr but not exercised by
	// any existing read/write test
	res = fs_ops.getattr("/29.0701F8FE6677F4/latch.0", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));

	// non-numeric BYTE write
	res = fs_ops.write("/29.0701F8FE6677F4/BYTE", (char*)"nope", 4, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);

	// BYTE write that parses but doesn't fit in an int: w_byte()'s
	// std::out_of_range branch, unlike its std::invalid_argument one
	// above, was never exercised
	res = fs_ops.write("/29.0701F8FE6677F4/BYTE", (char*)"99999999999999999999", 21, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);

	// same two exceptions on w_pio(), neither previously exercised
	res = fs_ops.write("/29.0701F8FE6677F4/PIO.0", (char*)"nope", 4, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);
	res = fs_ops.write("/29.0701F8FE6677F4/PIO.0", (char*)"99999999999999999999", 21, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);

	// same two exceptions on w_pin_func(), neither previously exercised
	res = fs_ops.write("/29.0701F8FE6677F4/pin.0/func", (char*)"nope", 4, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);
	res = fs_ops.write("/29.0701F8FE6677F4/pin.0/func", (char*)"99999999999999999999", 21, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);

	// never exercised: writes the device's cfg block back over the bus
	EXPECT_EQ(dev->cfg_write(dev->cfg), DS2408_CFG_SIZE);

	// OwDev::fs_attr()'s empty-path guard: no FUSE caller ever passes
	// an empty path (the ROM prefix is always still attached), so it's
	// only reachable by calling the base implementation directly
	std::string empty;
	EXPECT_EQ(dev->fs_attr(empty), 0);

	// a generic (non-"name") attribute, e.g. "poll", takes the
	// suglen-return branch that "name" itself doesn't
	res = fs_ops.getattr("/29.0701F8FE6677F4/poll", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));

	// non-numeric "poll" write
	res = fs_ops.write("/29.0701F8FE6677F4/poll", (char*)"nope", 4, 0, nullptr);
	EXPECT_EQ(res, -1);
}

TEST_F(FsTest, WriteReadDevLevel) {
	LogLevel lvl = logger.get_level();
	char buf[128];
	int res;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// writing BYTE/PIO.* below goes over the (simulated) bus via
	// pio_set(), which needs dev->ds; only begin() assigns it, and
	// update_device() deliberately doesn't call it (see its comment)
	ow.begin();
	buf[0] = '3';
	buf[1] = '5';
	buf[2] = '\0';
	res = fs_ops.write("/29.0701F8FE6677F4/pin.0/func", buf, 3, 0, nullptr);
	EXPECT_EQ(res, 3);

	buf[0] = '0';
	buf[1] = '\0';
	fs_ops.write("/29.0701F8FE6677F4/BYTE", buf, 2, 0, nullptr);
	//logger.set_level(LogLevel::VERBOSE);
	fs_ops.write("/29.0701F8FE6677F4/PIO.0", buf, 2, 0, nullptr);
	res = fs_ops.read("/29.0701F8FE6677F4/PIO.0", buf, 2, 0, nullptr);
	EXPECT_STREQ(buf, "0");
	buf[0] = '5';
	buf[1] = '0';
	buf[2] = '\0';
	fs_ops.write("/29.0701F8FE6677F4/PIO.0", buf, 3, 0, nullptr);
	res = fs_ops.read("/29.0701F8FE6677F4/PIO.0", buf, 3, 0, nullptr);
	EXPECT_STREQ(buf, "50");
	// the raw output latch: the PWM pin's bit is always written as 1,
	// its level is driven by the level commands (see pwm_mask())
	res = fs_ops.read("/29.0701F8FE6677F4/BYTE", buf, 3, 0, nullptr);
	EXPECT_STREQ(buf, "1");
	buf[0] = '0';
	buf[1] = '\0';
	fs_ops.write("/29.0701F8FE6677F4/PIO.0", buf, 2, 0, nullptr);
	res = fs_ops.read("/29.0701F8FE6677F4/BYTE", buf, 3, 0, nullptr);
	EXPECT_STREQ(buf, "1");
	logger.set_level(lvl);
}

// Test root directory attributes
TEST_F(FsTest, SettingsDirectoryAttr) {
	struct stat st;
	int res = fs_ops.getattr("/settings", &st, nullptr);

	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	res = fs_ops.open("/settings/log",  nullptr);
	EXPECT_EQ(res, 0);
	res = fs_ops.getattr("/settings/log", &st, nullptr);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	LogLevel prev_lvl = logger.get_level();
	char buf[3];
	buf[0] = '7';
	buf[1] = '\0';
	res = fs_ops.write("/settings/log", buf, 2, 0, nullptr);
	int lvl = (int)logger.get_level();
	fs_ops.read("/settings/log", buf, 2, 0, nullptr);
	EXPECT_EQ(buf[0], '0' + lvl);
	buf[0] = '3';
	res = fs_ops.write("/settings/log", buf, 2, 0, nullptr);
	lvl = (int)logger.get_level();
	EXPECT_EQ(lvl, 3);
	buf[0] = '9';
	res = fs_ops.write("/settings/log", buf, 2, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);

	logger.set_level(prev_lvl);

	res = fs_ops.getattr("/settings/poll", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	res = fs_ops.open("/settings/poll",  nullptr);
	EXPECT_EQ(res, 0);
	res = fs_ops.read("/settings/poll", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 1);
	buf[0] = '1';
	buf[1] = '0';
	buf[2] = '\0';
	res = fs_ops.write("/settings/poll", buf, 3, 0, nullptr);
	EXPECT_EQ(res, 3);
}

// Test root directory attributes
TEST_F(FsTest, SettingsDirectory) {
	char buf[1024];

	struct stat st;
	int res = fs_ops.getattr("/settings", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	res = fs_ops.readdir("/settings", buf, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, 0);
}

TEST_F(FsTest, PseudoArduinoDev) {
	//LogLevel lvl = logger.get_level();
	struct stat st;
	char buf[128];
	int res;

	ow.update_device(1, "AD.0900F8FF6677E2");
	ow.update_data();
	ow.begin();
	res = fs_ops.getattr("/AD.0900F8FF6677E2", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	res = fs_ops.readdir("/AD.0900F8FF6677E2", nullptr, filler, 0, nullptr, FUSE_READDIR_PLUS);
	EXPECT_EQ(res, 0);

	res = fs_ops.getattr("/AD.0900F8FF6677E2/power", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	res = fs_ops.read("/AD.0900F8FF6677E2/power", buf, 32, 0, nullptr);
	// set to output
	buf[0] = '1';
	buf[1] = '6';
	buf[2] = '\0';
	res = fs_ops.getattr("/AD.0900F8FF6677E2/mode", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_FALSE(S_ISDIR(st.st_mode));
	EXPECT_TRUE(S_ISREG(st.st_mode));
	res = fs_ops.write("/AD.0900F8FF6677E2/mode", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 2);
	res = fs_ops.read("/AD.0900F8FF6677E2/mode", buf, 32, 0, nullptr);
	EXPECT_EQ(res, 2);
	EXPECT_STREQ(buf, "16");
	res = fs_ops.write("/AD.0900F8FF6677E2/test", buf, 1, 0, nullptr);
	EXPECT_EQ(res, 1);

	buf[0] = '3';
	buf[1] = '\0';
	//res = fs_ops.write("/AD.0900F8FF6677E2/power", buf, 2, 0, nullptr);
	//EXPECT_EQ(res, 2);

	// interrupt-handling timing stats, no samples recorded yet
	res = fs_ops.read("/AD.0900F8FF6677E2/int_min", buf, 32, 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_STREQ(buf, "0");
	res = fs_ops.read("/AD.0900F8FF6677E2/int_max", buf, 32, 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_STREQ(buf, "0");
	res = fs_ops.read("/AD.0900F8FF6677E2/int_avg", buf, 32, 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_STREQ(buf, "0");

	// paths not handled by Ard_i2c itself fall back to the base OwDev
	// read/write implementation
	res = fs_ops.write("/AD.0900F8FF6677E2/name", (char*)"arduino", 8, 0, nullptr);
	EXPECT_GT(res, 0);
	res = fs_ops.read("/AD.0900F8FF6677E2/name", buf, 32, 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_STREQ(buf, "arduino");

	// device lifecycle / interrupt handling, unreachable through the
	// FUSE read/write API
	Ard_i2c* arduino = (Ard_i2c*)ow.find(1, 9, 0xAD);
	ASSERT_NE(arduino, nullptr);
	arduino->begin();
	// no-ops without USE_I2C, just exercised for coverage
	arduino->interrupt();
	arduino->end();
}

TEST_F(FsTest, MalformedBusPaths) {
	struct stat st;
	int res;

	// "bus." with no digits following it at all
	res = fs_ops.getattr("/bus.x", &st, nullptr);
	EXPECT_EQ(res, -ENOENT);
	// well-formed but out of MAX_BUS range
	res = fs_ops.getattr("/bus.99", &st, nullptr);
	EXPECT_EQ(res, -ENOENT);
}

TEST_F(FsTest, StatusDirectory) {
	struct stat st;
	int res;
	char buf[1024];
	std::vector<std::string> seen;
	auto record = [](void* b, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(b)->push_back(name);
		return 0;
	};
	auto has = [&](const char* n) {
		return std::find(seen.begin(), seen.end(), n) != seen.end();
	};

	res = fs_ops.getattr("/status", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	// listed in the root, /log is gone
	fs_ops.readdir("/", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("status"));
	EXPECT_FALSE(has("log"));
	EXPECT_EQ(fs_ops.getattr("/log", &st, nullptr), -ENOENT);
	EXPECT_NE(fs_ops.getattr("/log/1wire.vcd", &st, nullptr), 0);

	seen.clear();
	res = fs_ops.readdir("/status", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(has("1wire.vcd"));
	EXPECT_TRUE(has("version"));
	EXPECT_TRUE(has("health"));

	res = fs_ops.getattr("/status/1wire.vcd", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_GT(st.st_size, 0);
	EXPECT_EQ(fs_ops.open("/status/1wire.vcd", nullptr), 0);

	// version: the release, maybe with the git hash; size matches
	res = fs_ops.getattr("/status/version", &st, nullptr);
	EXPECT_EQ(res, 0);
	res = fs_ops.read("/status/version", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, st.st_size);
	std::string v(buf);
	EXPECT_EQ(v.rfind(IN10DFS_VERSION, 0), 0u) << v;
	EXPECT_EQ(v.back(), '\n');
	EXPECT_EQ(v, std::string(version_string()) + "\n");

	// health: warnings and errors are counted even when not shown
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	uint64_t w0 = logger.warnings().count, e0 = logger.errors().count;
	logger.warn("status test warning");
	logger.error("status test error");
	logger.set_level(lvl);
	EXPECT_EQ(logger.warnings().count, w0 + 1);
	EXPECT_EQ(logger.errors().count, e0 + 1);

	res = fs_ops.getattr("/status/health", &st, nullptr);
	EXPECT_EQ(res, 0);
	res = fs_ops.read("/status/health", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, st.st_size);
	std::string h(buf);
	EXPECT_EQ(h.rfind("uptime ", 0), 0u) << h;
	EXPECT_NE(h.find(std::format("\nwarnings {}\n", w0 + 1)), std::string::npos) << h;
	EXPECT_NE(h.find(std::format("\nerrors {}\n", e0 + 1)), std::string::npos) << h;
	EXPECT_NE(h.find(" status test warning\n"), std::string::npos) << h;
	EXPECT_NE(h.find(" status test error\n"), std::string::npos) << h;
}

TEST_F(FsTest, ReaddirBusLevel) {
	int res;

	ow.update_device(0, "29.0300FDFF6677F9");
	ow.update_data();
	// lists every device registered on bus 0, exercising the bus-level
	// (as opposed to device-level) branch of fs_readdir
	res = fs_ops.readdir("/bus.0", nullptr, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, 0);
}

TEST_F(FsTest, ReaddirBusLevelFiltersByBus) {
	// readdir("/bus.N") must list only devices whose own bus is N -
	// ReaddirBusLevel above only checks the return code, not which
	// devices actually show up, so it would miss a device from another
	// bus leaking into the listing
	ow.update_device(0, "29.0600FDFF6677F0");
	ow.update_device(1, "29.0700FDFF6677F1");
	ow.update_data();
	// update() overwrites the ROM's last byte with a real CRC8 (see
	// OwDev::update()), so the string above is not what ends up
	// registered - look the devices up instead of assuming it
	OwDev* dev0 = ow.find(0, 0x06, 0x29);
	OwDev* dev1 = ow.find(1, 0x07, 0x29);
	ASSERT_NE(dev0, nullptr);
	ASSERT_NE(dev1, nullptr);

	auto record_filler = [](void* buf, const char* name, const struct stat*,
							 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};

	std::vector<std::string> seen0;
	int res = fs_ops.readdir("/bus.0", &seen0, record_filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, 0);
	EXPECT_NE(std::find(seen0.begin(), seen0.end(), dev0->rom), seen0.end());
	EXPECT_EQ(std::find(seen0.begin(), seen0.end(), dev1->rom), seen0.end());

	std::vector<std::string> seen1;
	res = fs_ops.readdir("/bus.1", &seen1, record_filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, 0);
	EXPECT_NE(std::find(seen1.begin(), seen1.end(), dev1->rom), seen1.end());
	EXPECT_EQ(std::find(seen1.begin(), seen1.end(), dev0->rom), seen1.end());
}

TEST_F(FsTest, ReaddirDeviceLevelErrors) {
	int res;

	// subpath under a device directory that isn't a well-formed ROM
	res = fs_ops.readdir("/not-a-rom", nullptr, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, -ENOENT);
	// well-formed ROM shape, but never registered
	res = fs_ops.readdir("/00.000000000000AA/x", nullptr, filler, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_EQ(res, -ENOENT);
}

TEST_F(FsTest, OpenFallback) {
	// not a settings/log path, not a device ROM: falls back to
	// SwitchHandler::fs_open()
	int res = fs_ops.open("/switches/list", nullptr);
	EXPECT_EQ(res, 0);
}

TEST_F(FsTest, SettingsWriteErrors) {
	int res;

	res = fs_ops.write("/settings/log", (char*)"nope", 4, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);
	res = fs_ops.write("/settings/poll", (char*)"nope", 4, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);

	// /settings/plugins is a directory, so it is not a write target
	// itself - the write falls through to the generic device/switch
	// handling, which does not recognize this path either
	res = fs_ops.write("/settings/plugins", (char*)"", 0, 0, nullptr);
	EXPECT_EQ(res, -ENOENT);
}

TEST_F(FsTest, PluginDirLists) {
	struct stat st;
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};

	// the plugins entry is a directory now, not a 1024 byte file
	int res = fs_ops.getattr("/settings/plugins", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));

	plugins.add("example");
	res = fs_ops.readdir("/settings/plugins", &seen, record, 0, nullptr,
		(enum fuse_readdir_flags)0);
	EXPECT_EQ(res, 0);
	EXPECT_NE(std::find(seen.begin(), seen.end(), "example"), seen.end());
}

TEST_F(FsTest, PluginFileAttrAndRead) {
	struct stat st;
	char buf[1024];

	plugins.add("example");

	// a loaded plugin shows up as a directory ...
	int res = fs_ops.getattr("/settings/plugins/example", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	EXPECT_EQ(fs_ops.open("/settings/plugins/example", nullptr), 0);

	// ... with its config as a file ...
	res = fs_ops.getattr("/settings/plugins/example/config", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_GT(st.st_size, 0);
	res = fs_ops.read("/settings/plugins/example/config", buf, sizeof(buf), 0, nullptr);
	ASSERT_GT(res, 0);
	EXPECT_NE(std::string(buf, res).find("enabled"), std::string::npos);

	// ... and a file per setting, a boolean reads as JSON
	res = fs_ops.getattr("/settings/plugins/example/enabled", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	res = fs_ops.read("/settings/plugins/example/enabled", buf, sizeof(buf), 0, nullptr);
	ASSERT_GT(res, 0);
	EXPECT_EQ(std::string(buf, res), "true\n");
	// a file is no directory, and there is no setting that is not there
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/example/enabled/deeper", &st, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/example/deeper", &st, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.read("/settings/plugins/example/deeper", buf, sizeof(buf), 0, nullptr), -ENOENT);

	// one that is not loaded does not exist
	res = fs_ops.getattr("/settings/plugins/no_such_plugin", &st, nullptr);
	EXPECT_EQ(res, -ENOENT);
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/no_such_plugin/config", &st, nullptr), -ENOENT);
}

TEST_F(FsTest, PluginCreateLoadsAndRmUnloads) {
	struct stat st;

	// start from a known state: not loaded
	plugins.remove("example");
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/example", &st, nullptr), -ENOENT);

	// touch loads it (create + utimens are what touch actually calls)
	EXPECT_EQ(fs_ops.create("/settings/plugins/example", 0666, nullptr), 0);
	EXPECT_EQ(fs_ops.utimens("/settings/plugins/example", nullptr, nullptr), 0);
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/example", &st, nullptr), 0);
	// touching it again is harmless
	EXPECT_EQ(fs_ops.create("/settings/plugins/example", 0666, nullptr), 0);

	// writing rm to its config unloads it again, newline from a shell
	// redirect included
	int res = fs_ops.write("/settings/plugins/example/config", (char*)"rm\n", 3, 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/example", &st, nullptr), -ENOENT);

	// removing it twice reports the second as missing
	EXPECT_EQ(fs_ops.write("/settings/plugins/example/config", (char*)"rm", 2, 0, nullptr), -ENOENT);

	// mkdir loads it as well, rmdir (rm -r) unloads it
	EXPECT_EQ(fs_ops.mkdir("/settings/plugins/example", 0755), 0);
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/example", &st, nullptr), 0);
	EXPECT_EQ(fs_ops.rmdir("/settings/plugins/example"), 0);
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/example", &st, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.rmdir("/settings/plugins/example"), -ENOENT);
	// nothing else can be made or removed
	EXPECT_EQ(fs_ops.mkdir("/settings/other", 0755), -EPERM);
	EXPECT_EQ(fs_ops.mkdir("/settings/plugins", 0755), -EPERM);
	EXPECT_EQ(fs_ops.rmdir("/settings/plugins/example/config"), -EPERM);
	EXPECT_EQ(fs_ops.rmdir("/settings/poll"), -EPERM);

	plugins.add("example"); // restore for the other tests
}

TEST_F(FsTest, PluginTouchReloadsExisting) {
	struct stat st;

	plugins.add("example");
	ASSERT_EQ(fs_ops.getattr("/settings/plugins/example", &st, nullptr), 0);

	// give the reload something to find: a trailing byte changes the
	// library's content hash without stopping the ELF from loading
	std::filesystem::path lib = exec_path() / "libexample.so";
	std::filesystem::path backup = exec_path() / "libexample.so.orig";
	std::filesystem::copy_file(lib, backup,
		std::filesystem::copy_options::overwrite_existing);
	{
		std::ofstream out(lib, std::ios::binary | std::ios::app);
		out.put('\0');
	}

	// touch on a file that already exists never reaches create(): the
	// kernel resolves it and calls open()+utimens(), so utimens is what
	// has to perform the reload
	EXPECT_EQ(fs_ops.utimens("/settings/plugins/example", nullptr, nullptr), 0);

	// it really reloaded: an explicit reload now finds nothing left to
	// do, whereas it would report one if utimens had skipped it
	EXPECT_EQ(plugins.reload(), 0);
	// and the plugin is still loaded and working
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/example", &st, nullptr), 0);
	EXPECT_EQ(plugins.action(ACT_READY), 1);

	std::filesystem::copy_file(backup, lib,
		std::filesystem::copy_options::overwrite_existing);
	std::filesystem::remove(backup);
	plugins.reload();

	// touching anything else is still just a no-op success, so plain
	// touch on the rest of the filesystem keeps working
	EXPECT_EQ(fs_ops.utimens("/settings/poll", nullptr, nullptr), 0);
}

TEST_F(FsTest, PluginUnlinkUnloads) {
	struct stat st;

	plugins.add("example");
	ASSERT_EQ(fs_ops.getattr("/settings/plugins/example", &st, nullptr), 0);

	// rm on the plugin file unloads it
	EXPECT_EQ(fs_ops.unlink("/settings/plugins/example"), 0);
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/example", &st, nullptr), -ENOENT);
	// a second rm has nothing left to remove
	EXPECT_EQ(fs_ops.unlink("/settings/plugins/example"), -ENOENT);

	// nothing outside the plugins directory may be deleted
	EXPECT_EQ(fs_ops.unlink("/settings/poll"), -EPERM);
	EXPECT_EQ(fs_ops.unlink("/29.0701F8FE6677F4/name"), -EPERM);

	plugins.add("example"); // restore for the other tests
}

TEST_F(FsTest, PluginWriteErrors) {
	plugins.add("example");

	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	// only rm and reload are understood
	EXPECT_EQ(fs_ops.write("/settings/plugins/example/config", (char*)"wat", 3, 0, nullptr), -EINVAL);
	logger.set_level(lvl);

	// reload is accepted
	EXPECT_GT(fs_ops.write("/settings/plugins/example/config", (char*)"reload\n", 7, 0, nullptr), 0);
	// a setting is written as a value; the example takes any
	EXPECT_EQ(fs_ops.write("/settings/plugins/example/enabled", (char*)"false\n", 6, 0, nullptr), 6);
	// one the plugin does not have, and a directory, are refused
	EXPECT_EQ(fs_ops.write("/settings/plugins/example/nothing", (char*)"1", 1, 0, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.create("/settings/plugins/example/nothing", 0666, nullptr), -EPERM);
	EXPECT_EQ(fs_ops.create("/settings/plugins/example/config", 0666, nullptr), -EEXIST);

	// creating is only allowed under the plugins directory
	EXPECT_EQ(fs_ops.create("/settings/poll", 0666, nullptr), -EPERM);
	EXPECT_EQ(fs_ops.create("/29.0701F8FE6677F4/name", 0666, nullptr), -EPERM);
	// and only for a library that actually exists
	logger.set_level(LogLevel::NONE);
	EXPECT_EQ(fs_ops.create("/settings/plugins/no_such_plugin", 0666, nullptr), -ENOENT);
	logger.set_level(lvl);
}

// The scripts of the scripting plugin are directories of their own
// below it, with the options of the config as files.
// scripts added and stopped at runtime, a whole config written as JSON
TEST_F(FsTest, PluginScriptAddRemove) {
	if (!std::filesystem::exists(exec_path() / "libjsengine.so"))
		GTEST_SKIP() << "built without quickjs";
	struct stat st;
	char buf[64];
	auto wr = [](const char* path, const std::string& s) {
		return fs_ops.write(path, s.c_str(), s.size(), 0, nullptr);
	};
	std::string a = (std::filesystem::current_path() / "base_test.js").string();
	std::string b = (std::filesystem::current_path() / "add_test.js").string();
	std::ofstream(a) << "function onAction(c) { return c == 3 ? 1 : 0; }\n";
	std::ofstream(b) << R"JS(
		function onRead(p) { return "yes"; }
		function onAction(c) {
			if (c == 2)
				ow.file_add("js/added", 8);
			return c == 3 ? 10 : 0;
		}
	)JS";

	plugins.remove("jsengine");
	plugins.load(json{ { "jsengine", { { "script", a } } } });
	plugins.action(ACT_INITIALIZED);
	EXPECT_EQ(plugins.action(ACT_READY), 1);

	// "add" is a file; a path written to it starts that script, which
	// gets the start-up events it missed (its file is there)
	ASSERT_EQ(fs_ops.getattr("/settings/plugins/jsengine/add", &st, nullptr), 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(wr("/settings/plugins/jsengine/add", b + "\n"), (int)b.size() + 1);
	EXPECT_EQ(plugins.action(ACT_READY), 11);
	EXPECT_EQ(plugins.file_read("js/added", buf, sizeof(buf)), 3);
	EXPECT_EQ(plugins.config_of("jsengine")["scripts"].size(), 2u);
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/jsengine/add_test", &st, nullptr), 0);
	// once only, an existing file, an absolute path
	EXPECT_EQ(wr("/settings/plugins/jsengine/add", b), -EEXIST);
	EXPECT_EQ(wr("/settings/plugins/jsengine/add", "/no/such.js"), -ENOENT);
	EXPECT_EQ(wr("/settings/plugins/jsengine/add", "add_test.js"), -ENOENT);

	// rmdir stops it, its files go with it
	EXPECT_EQ(fs_ops.rmdir("/settings/plugins/jsengine/add_test"), 0);
	EXPECT_EQ(plugins.action(ACT_READY), 1);
	EXPECT_LT(plugins.file_read("js/added", buf, sizeof(buf)), 0);
	EXPECT_EQ(plugins.config_of("jsengine"), (json{ { "script", a } }));
	EXPECT_EQ(fs_ops.rmdir("/settings/plugins/jsengine/add_test"), -ENOENT);
	EXPECT_EQ(fs_ops.unlink("/settings/plugins/jsengine/base_test/path"), -EPERM);
	// nothing below another plugin can be removed
	plugins.load(json{ { "example", json::object() } });
	EXPECT_EQ(fs_ops.unlink("/settings/plugins/example/enabled"), -EPERM);
	plugins.remove("example");

	// a JSON object written to config replaces the whole config
	EXPECT_EQ(wr("/settings/plugins/jsengine/config", "{\"script\": \"" + b + "\"}\n"),
		(int)b.size() + 15);
	EXPECT_EQ(plugins.action(ACT_READY), 10);
	EXPECT_EQ(wr("/settings/plugins/jsengine/config", "{bad"), -EINVAL);
	EXPECT_EQ(wr("/settings/plugins/jsengine/config", "[1]"), -EINVAL);
	EXPECT_EQ(plugins.action(ACT_READY), 10);

	plugins.remove("jsengine");
	std::filesystem::remove(a);
	std::filesystem::remove(b);
}

// the OPTIONS of a script: every one has its file with the default,
// set or not; a write sets it, keeping a string a string
TEST_F(FsTest, PluginScriptDefaults) {
	if (!std::filesystem::exists(exec_path() / "libjsengine.so"))
		GTEST_SKIP() << "built without quickjs";
	struct stat st;
	char buf[64];
	auto rd = [&](const char* path) {
		int n = fs_ops.read(path, buf, sizeof(buf), 0, nullptr);
		return n > 0 ? std::string(buf, (size_t)n) : std::to_string(n);
	};
	auto wr = [](const char* path, const std::string& s) {
		return fs_ops.write(path, s.c_str(), s.size(), 0, nullptr);
	};
	std::string a = (std::filesystem::current_path() / "opt_test.js").string();
	std::ofstream(a) << R"JS(
		const OPTIONS = {
			level: { default: 3, type: "number", min: 0, max: 9 },
			name: { default: "x", type: "string" },
			code: { default: "", type: "string" },
			grp: { a: { default: true } },
			map: { default: {}, type: "json" },
			rooms: { default: {}, type: "json", tree: true },
		};
		ow.file_add("js/level", 8);
		function onRead(p) { return String(ow.config("level", -1)); }
	)JS";
	plugins.remove("jsengine");
	plugins.load(json{ { "jsengine", { { "scripts", json::array({
		{ { "path", a }, { "options", { { "name", "set" },
			{ "rooms", { { "living", { { "sensor", "28.1" } } } } } } } } }) } } } });

	// not set: there with the default, the group a directory
	ASSERT_EQ(fs_ops.getattr("/settings/plugins/jsengine/opt_test/options/level", &st, nullptr), 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(rd("/settings/plugins/jsengine/opt_test/options/level"), "3\n");
	EXPECT_EQ(rd("/settings/plugins/jsengine/opt_test/options/name"), "set\n");
	ASSERT_EQ(fs_ops.getattr("/settings/plugins/jsengine/opt_test/options/grp", &st, nullptr), 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	EXPECT_EQ(rd("/settings/plugins/jsengine/opt_test/options/grp/a"), "true\n");
	// the script itself sees only what is set
	EXPECT_EQ(plugins.file_read("js/level", buf, sizeof(buf)), 2);
	EXPECT_EQ(std::string(buf, 2), "-1");

	// a write sets it; a string default keeps a number-like text a string
	EXPECT_EQ(wr("/settings/plugins/jsengine/opt_test/options/level", "5\n"), 2);
	EXPECT_EQ(plugins.file_read("js/level", buf, sizeof(buf)), 1);
	EXPECT_EQ(wr("/settings/plugins/jsengine/opt_test/options/code", "0123"), 4);
	EXPECT_EQ(wr("/settings/plugins/jsengine/opt_test/options/grp/a", "false"), 5);
	json o = plugins.options_of("jsengine")["opt_test"]["options"];
	EXPECT_EQ(o, (json{ { "name", "set" }, { "level", 5 }, { "code", "0123" }, { "grp", { { "a", false } } },
		{ "rooms", { { "living", { { "sensor", "28.1" } } } } } }));
	// one it does not have is still refused
	EXPECT_EQ(wr("/settings/plugins/jsengine/opt_test/options/nothing", "1"), -ENOENT);

	// a JSON setting with an object for a value is a file, not a directory
	const char* map = "/settings/plugins/jsengine/opt_test/options/map";
	ASSERT_EQ(fs_ops.getattr(map, &st, nullptr), 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(rd(map), "{}\n");
	EXPECT_EQ(wr(map, "{\"TV\": 2}\n"), 10);
	EXPECT_EQ(rd(map), "{\"TV\":2}\n");
	ASSERT_EQ(fs_ops.getattr(map, &st, nullptr), 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(wr(map, "{\"TV\": 3}"), 9);
	EXPECT_EQ(plugins.options_of("jsengine")["opt_test"]["options"]["map"], (json{ { "TV", 3 } }));

	// one declared as a tree: a directory, its keys files
	ASSERT_EQ(fs_ops.getattr("/settings/plugins/jsengine/opt_test/options/rooms", &st, nullptr), 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	ASSERT_EQ(fs_ops.getattr("/settings/plugins/jsengine/opt_test/options/rooms/living", &st, nullptr), 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	EXPECT_EQ(rd("/settings/plugins/jsengine/opt_test/options/rooms/living/sensor"), "28.1\n");
	EXPECT_EQ(wr("/settings/plugins/jsengine/opt_test/options/rooms/living/sensor", "28.2"), 4);
	EXPECT_EQ(plugins.options_of("jsengine")["opt_test"]["options"]["rooms"]["living"]["sensor"], "28.2");
	// a new one in it, as echo ... > file makes it
	const char* solar = "/settings/plugins/jsengine/opt_test/options/rooms/living/solar";
	EXPECT_EQ(fs_ops.create(solar, 0666, nullptr), 0);
	EXPECT_EQ(wr(solar, "{\"less\": 0.5}\n"), 14);
	EXPECT_EQ(plugins.options_of("jsengine")["opt_test"]["options"]["rooms"]["living"]["solar"],
		(json{ { "less", 0.5 } }));

	// the settings page's view: the schema and what is set
	json all = plugins.settings_all();
	ASSERT_GE(all.size(), 2u);
	EXPECT_EQ(all[0]["name"], "in10dfs");
	EXPECT_TRUE(all[0]["schema"].contains("log"));
	EXPECT_EQ(all[0]["options"]["save_interval"], 0);
	EXPECT_EQ(all[1]["schema"]["opt_test"]["options"]["level"]["max"], 9);
	EXPECT_EQ(plugins.setting_write("jsengine", { "opt_test", "options", "level" }, "7"), 0);
	EXPECT_EQ(plugins.options_of("jsengine")["opt_test"]["options"]["level"], 7);
	EXPECT_EQ(plugins.setting_write("in10dfs", { "save_interval" }, "60"), 0);
	EXPECT_EQ(plugins.settings_all()[0]["options"]["save_interval"], 60);
	EXPECT_EQ(plugins.setting_write("in10dfs", { "save_interval" }, "0"), 0);
	EXPECT_EQ(plugins.setting_write("in10dfs", { "unplug" }, "x"), -ENOENT);

	plugins.remove("jsengine");
	std::filesystem::remove(a);
}

TEST_F(FsTest, PluginScriptOptions) {
	if (!std::filesystem::exists(exec_path() / "libjsengine.so"))
		GTEST_SKIP() << "built without quickjs";
	struct stat st;
	char buf[256];
	std::vector<std::string> seen;
	auto record = [](void* b, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(b)->push_back(name);
		return 0;
	};
	auto rd = [&](const char* path) {
		int n = fs_ops.read(path, buf, sizeof(buf), 0, nullptr);
		return n < 0 ? std::string("E") + std::to_string(-n) : std::string(buf, n);
	};
	std::string js = (std::filesystem::current_path() / "opts_test.js").string();
	std::ofstream(js) << "function onAction(c, v, d) { return c == 3 ? ow.config('quiet', 1) : 0; }\n";

	plugins.remove("jsengine");
	plugins.load(json{ { "jsengine", { { "scripts", json::array({
		json{ { "path", js }, { "options", { { "quiet", 5 }, { "caption", "Bell" } } } } }) } } } });

	// a directory per script, its path and options in it
	ASSERT_EQ(fs_ops.getattr("/settings/plugins/jsengine/opts_test", &st, nullptr), 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	ASSERT_EQ(fs_ops.readdir("/settings/plugins/jsengine/opts_test/options", &seen, record,
		0, nullptr, (enum fuse_readdir_flags)0), 0);
	EXPECT_NE(std::find(seen.begin(), seen.end(), "quiet"), seen.end());
	EXPECT_NE(std::find(seen.begin(), seen.end(), "caption"), seen.end());
	EXPECT_EQ(rd("/settings/plugins/jsengine/opts_test/path"), js + "\n");
	EXPECT_EQ(rd("/settings/plugins/jsengine/opts_test/options/quiet"), "5\n");
	EXPECT_EQ(rd("/settings/plugins/jsengine/opts_test/options/caption"), "Bell\n");
	// the scripts the config knows are all it lists
	EXPECT_EQ(fs_ops.getattr("/settings/plugins/jsengine/other", &st, nullptr), -ENOENT);

	// the script reads it with ow.config(), 5 and not the default 1
	int base = plugins.action(ACT_READY);
	EXPECT_EQ(base % 100, 5 % 100);

	// a write takes effect at once; a number stays one, text a string
	EXPECT_EQ(fs_ops.write("/settings/plugins/jsengine/opts_test/options/quiet", (char*)"9\n", 2, 0, nullptr), 2);
	EXPECT_EQ(plugins.action(ACT_READY), base + 4);
	EXPECT_EQ(rd("/settings/plugins/jsengine/opts_test/options/quiet"), "9\n");
	EXPECT_EQ(fs_ops.write("/settings/plugins/jsengine/opts_test/options/caption", (char*)"123", 3, 0, nullptr), 3);
	EXPECT_EQ(plugins.config_of("jsengine")["scripts"][0]["options"]["caption"], "123");

	// a new one is created, then written
	EXPECT_EQ(fs_ops.create("/settings/plugins/jsengine/opts_test/options/more", 0666, nullptr), 0);
	EXPECT_EQ(fs_ops.write("/settings/plugins/jsengine/opts_test/options/more", (char*)"[1,2]", 5, 0, nullptr), 5);
	EXPECT_EQ(plugins.config_of("jsengine")["scripts"][0]["options"]["more"], json::array({1, 2}));

	// not the path, not a directory, not a setting of another script
	EXPECT_EQ(fs_ops.write("/settings/plugins/jsengine/opts_test/path", (char*)"x", 1, 0, nullptr), -EPERM);
	EXPECT_EQ(fs_ops.write("/settings/plugins/jsengine/opts_test/options", (char*)"x", 1, 0, nullptr), -EISDIR);
	EXPECT_EQ(fs_ops.write("/settings/plugins/jsengine/nothing/options/x", (char*)"x", 1, 0, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.create("/settings/plugins/jsengine/opts_test/other/x", 0666, nullptr), -ENOENT);

	// and what is saved: the options go with the script
	json saved = plugins.save();
	EXPECT_EQ(saved["jsengine"]["scripts"][0]["options"]["quiet"], 9);
	EXPECT_EQ(saved["jsengine"]["scripts"][0]["path"], js);

	// a plain path without options is kept as it was written
	plugins.remove("jsengine");
	plugins.load(json{ { "jsengine", { { "script", js } } } });
	EXPECT_EQ(plugins.config_of("jsengine"), (json{ { "script", js } }));
	EXPECT_EQ(plugins.action(ACT_READY) % 100, 1);
	plugins.remove("jsengine");
	std::filesystem::remove(js);
}

TEST_F(FsTest, SettingsWriteOutOfRange) {
	// "nope" above exercises std::invalid_argument; a numeric string
	// that overflows int exercises the separate std::out_of_range catch
	int res;
	char buf[32] = "99999999999999999999";

	res = fs_ops.write("/settings/log", buf, strlen(buf), 0, nullptr);
	EXPECT_EQ(res, -EINVAL);
	res = fs_ops.write("/settings/poll", buf, strlen(buf), 0, nullptr);
	EXPECT_EQ(res, -EINVAL);
}

TEST_F(FsTest, OpenWrong) {
	int res = fs_ops.open("/blabla.txt", nullptr);
	EXPECT_EQ(res, -ENOENT);
}

TEST_F(FsTest, ReadUnknownPathReturnsEnoent) {
	// not "switches", not a bus/rom path (no ".", so extractRom() never
	// matches): falls through every branch to the final -ENOENT
	char buf[32];
	int res = fs_ops.read("/totally/unknown/path", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, -ENOENT);
}

TEST_F(FsTest, DoubleSlashPathsAreNormalized) {
	// a stray extra leading slash - e.g. from a client that joins path
	// segments naively - leaves one "/" unconsumed by the generic
	// leading-slash strip every fs_* entry point does up front; both
	// extractRom() and extract_subpath() defensively absorb it rather
	// than failing the lookup
	ow.update_device(1, "29.1400FDFF6677F8");
	ow.update_data();
	OwDev* dev = ow.find(1, 0x14, 0x29);
	ASSERT_NE(dev, nullptr);
	char buf[32];

	std::string path = "//" + dev->rom + "/name";
	int res = fs_ops.read(path.c_str(), buf, sizeof(buf), 0, nullptr);
	EXPECT_GE(res, 0);

	path = "//uncached/" + dev->rom + "/name";
	res = fs_ops.read(path.c_str(), buf, sizeof(buf), 0, nullptr);
	EXPECT_GE(res, 0);
}

TEST_F(FsTest, AlarmReaddirSkipsNonAlarmingDevices) {
	// readdir("/alarm") lists only devices with alarm set; a device
	// present but not currently alarming must be filtered out
	ow.update_device(1, "29.1500FDFF6677F8");
	ow.update_data();
	OwDev* dev = ow.find(1, 0x15, 0x29);
	ASSERT_NE(dev, nullptr);
	dev->alarm = false;

	std::vector<std::string> seen;
	auto record_filler = [](void* buf, const char* name, const struct stat*,
							 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	int res = fs_ops.readdir("/alarm", &seen, record_filler, 0, nullptr, FUSE_READDIR_PLUS);
	EXPECT_EQ(res, 0);
	EXPECT_EQ(std::find(seen.begin(), seen.end(), dev->rom), seen.end());
}
TEST(Parse, Num) {
	auto num = [](const char* s) { return parse_num(s, std::strlen(s)); };

	EXPECT_EQ(num("120"), 120);
	EXPECT_EQ(num("0xFE"), 254);
	EXPECT_EQ(num("0Xfe"), 254);
	EXPECT_EQ(num("-5"), -5);
	EXPECT_EQ(num("-0x10"), -16);
	// no octal
	EXPECT_EQ(num("010"), 10);
	EXPECT_EQ(num("0"), 0);
	// echo's newline, white space and a NUL around it
	EXPECT_EQ(num(" 42\n"), 42);
	EXPECT_EQ(parse_num("7\0", 2), 7);
	// only size bytes are taken
	EXPECT_EQ(parse_num("123", 2), 12);

	EXPECT_THROW(num(""), std::invalid_argument);
	EXPECT_THROW(num("  "), std::invalid_argument);
	EXPECT_THROW(num("abc"), std::invalid_argument);
	EXPECT_THROW(num("0x"), std::invalid_argument);
	EXPECT_THROW(num("12abc"), std::invalid_argument);
	EXPECT_THROW(num("0xFG"), std::invalid_argument);
	EXPECT_THROW(num("1 2"), std::invalid_argument);
	EXPECT_THROW(num("99999999999999999999"), std::out_of_range);
	EXPECT_THROW(num("99999999999"), std::out_of_range);
	EXPECT_THROW(num("0x100000000"), std::out_of_range);
}
TEST_F(FsTest, Ds2408HexWrite) {
	char buf[32];

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);

	std::strcpy(buf, "0xFE\n");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/threshold", buf, 5, 0, nullptr), 5);
	fs_ops.read("/29.0701F8FE6677F4/threshold", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "254");
	std::strcpy(buf, "0x10");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/brightness", buf, 4, 0, nullptr), 4);
	fs_ops.read("/29.0701F8FE6677F4/brightness", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "16");
	// used to be taken as 0, stoi() stopping at the x
	std::strcpy(buf, "0xZZ");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/threshold", buf, 4, 0, nullptr), -EINVAL);
	std::strcpy(buf, "12abc");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/threshold", buf, 5, 0, nullptr), -EINVAL);
	fs_ops.read("/29.0701F8FE6677F4/threshold", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "254");

	// extended port
	dev->cfg[CFG_FEAT_ID] = (uint8_t)~FEAT_TIMER;
	dev->cfg[CFG_VERS_ID] = 1;
	dev->cfg[CFG_VERS_ID + 1] = 10;
	std::strcpy(buf, "0xFE 0X01\n");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/extport", buf, 10, 0, nullptr), 10);
	fs_ops.read("/29.0701F8FE6677F4/extport", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "0xfe 0x01");
	// decimal, not octal
	std::strcpy(buf, "010 0");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/extport", buf, 5, 0, nullptr), 5);
	fs_ops.read("/29.0701F8FE6677F4/extport", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "0x0a 0x00");
	std::strcpy(buf, "1 2 3");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/extport", buf, 5, 0, nullptr), -EINVAL);
	std::strcpy(buf, "1 2x");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/extport", buf, 4, 0, nullptr), -EINVAL);
	std::strcpy(buf, "0x100 0");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/extport", buf, 7, 0, nullptr), -EINVAL);
}
TEST_F(FsTest, Ds2408ExtPort) {
	char buf[32];
	int res;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// extport_set() goes through custom_cmd(), which needs dev->ds
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	std::vector<std::string> seen;
	auto record_filler = [](void* buf, const char* name, const struct stat*,
							 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	auto listed = [&]() {
		seen.clear();
		fs_ops.readdir("/29.0701F8FE6677F4", &seen, record_filler, 0, nullptr, FUSE_READDIR_PLUS);
		return std::find(seen.begin(), seen.end(), "extport") != seen.end();
	};

	// only with FEAT_TIMER cleared on a firmware new enough to set it
	dev->cfg[CFG_FEAT_ID] = 0xff;
	dev->cfg[CFG_VERS_ID] = 1;
	dev->cfg[CFG_VERS_ID + 1] = 10;
	EXPECT_FALSE(listed());
	EXPECT_EQ(fs_ops.read("/29.0701F8FE6677F4/extport", buf, sizeof(buf), 0, nullptr), -ENOENT);
	std::strcpy(buf, "1 1");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/extport", buf, 3, 0, nullptr), -ENOENT);
	// from 1.9 on (FEAT_MIN_VERSION)
	dev->cfg[CFG_FEAT_ID] = (uint8_t)~FEAT_TIMER;
	dev->cfg[CFG_VERS_ID + 1] = 8;
	EXPECT_FALSE(listed());
	dev->cfg[CFG_VERS_ID + 1] = 9;
	EXPECT_TRUE(listed());

	res = fs_ops.read("/29.0701F8FE6677F4/extport", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 9);
	EXPECT_STREQ(buf, "0x00 0x00");

	// decimal and hex, DDRC first
	std::strcpy(buf, "0x0f 5");
	res = fs_ops.write("/29.0701F8FE6677F4/extport", buf, 6, 0, nullptr);
	EXPECT_EQ(res, 6);
	res = fs_ops.read("/29.0701F8FE6677F4/extport", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "0x0f 0x05");

	// both bytes needed, each 0..255; the value is left alone
	std::strcpy(buf, "0x0f");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/extport", buf, 4, 0, nullptr), -EINVAL);
	std::strcpy(buf, "1 256");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/extport", buf, 5, 0, nullptr), -EINVAL);
	std::strcpy(buf, "abc");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/extport", buf, 3, 0, nullptr), -EINVAL);
	fs_ops.read("/29.0701F8FE6677F4/extport", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "0x0f 0x05");
}
TEST_F(FsTest, Ds2408ThresholdBrightness) {
	char buf[32];
	int res;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// threshold_set()/brightness_set() go through custom_cmd(), which
	// needs dev->ds - only begin() assigns it
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);

	struct stat st;
	res = fs_ops.getattr("/29.0701F8FE6677F4/threshold", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	res = fs_ops.getattr("/29.0701F8FE6677F4/brightness", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));

	// defaults before anything was written or loaded
	ds2408 fresh("29.0701F8FE6677F4");
	EXPECT_EQ(fresh.to_json()["threshold"], 0);
	EXPECT_EQ(fresh.to_json()["brightness"], 0);

	std::strcpy(buf, "120");
	res = fs_ops.write("/29.0701F8FE6677F4/threshold", buf, 3, 0, nullptr);
	EXPECT_EQ(res, 3);

	// invalid input is rejected and leaves the value alone
	std::strcpy(buf, "abc");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/threshold", buf, 3, 0, nullptr), -EINVAL);
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/brightness", buf, 3, 0, nullptr), -EINVAL);
	std::strcpy(buf, "99999999999");
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/threshold", buf, 11, 0, nullptr), -EINVAL);
	res = fs_ops.read("/29.0701F8FE6677F4/threshold", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 3);
	EXPECT_STREQ(buf, "120");

	std::strcpy(buf, "80");
	res = fs_ops.write("/29.0701F8FE6677F4/brightness", buf, 2, 0, nullptr);
	EXPECT_EQ(res, 2);
	res = fs_ops.read("/29.0701F8FE6677F4/brightness", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 2);
	EXPECT_STREQ(buf, "80");

	// both are independent of each other
	res = fs_ops.read("/29.0701F8FE6677F4/threshold", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "120");

	// only the low byte goes to the device
	std::strcpy(buf, "300");
	fs_ops.write("/29.0701F8FE6677F4/threshold", buf, 3, 0, nullptr);
	fs_ops.read("/29.0701F8FE6677F4/threshold", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "44");
	std::strcpy(buf, "120");
	fs_ops.write("/29.0701F8FE6677F4/threshold", buf, 3, 0, nullptr);

	// both are persisted and restored with the device config
	json j = dev->to_json();
	EXPECT_EQ(j["threshold"], 120);
	EXPECT_EQ(j["brightness"], 80);
	ds2408 restored;
	restored.from_json(j);
	json r = restored.to_json();
	EXPECT_EQ(r["threshold"], 120);
	EXPECT_EQ(r["brightness"], 80);
}

// the energy per hour and per day, at the turn of the hour/day
TEST_F(FsTest, ArduinoEnergy) {
	char buf[32];

	ow.update_device(1, "AD.0900F8FF6677E2");
	ow.update_data();
	Ard_i2c* m = (Ard_i2c*)ow.find(1, 9, 0xAD);
	ASSERT_NE(m, nullptr);
	m->power_total = 1000;
	m->hour_key.clear();
	m->day_key.clear();
	m->last_hour_wh = m->last_day_wh = -1;
	m->ticked = false;
	m->saved_at = 0;
	// today 22:30 local time
	std::time_t now = std::time(nullptr);
	std::tm tm{};
	localtime_r(&now, &tm);
	tm.tm_hour = 22;
	tm.tm_min = 30;
	tm.tm_sec = 0;
	tm.tm_isdst = -1;
	std::time_t t = std::mktime(&tm);

	m->energy_tick(t);
	EXPECT_TRUE(m->hour_partial);
	EXPECT_TRUE(m->day_partial);
	EXPECT_EQ(fs_ops.read("/AD.0900F8FF6677E2/power_last_hour", buf, sizeof(buf), 0, nullptr), -ENODATA);

	// 23:00: the hour since the start, partial
	m->power_total += 100;
	m->energy_tick(t + 1800);
	EXPECT_EQ(m->last_hour_wh, 100);
	EXPECT_FALSE(m->hour_partial);
	int n = fs_ops.read("/AD.0900F8FF6677E2/power_last_hour", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, n > 0 ? n : 0), "100");
	// within the hour nothing changes
	m->power_total += 30;
	m->energy_tick(t + 3000);
	EXPECT_EQ(m->last_hour_wh, 100);

	// midnight: the last hour and the day (partial, it began before)
	m->energy_tick(t + 5400 + 1);
	EXPECT_EQ(m->last_hour_wh, 30);
	EXPECT_EQ(m->last_day_wh, 130);
	EXPECT_FALSE(m->day_partial);
	n = fs_ops.read("/AD.0900F8FF6677E2/power_last_day", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, n > 0 ? n : 0), "130");
	// "power" must not claim the new files nor they "power"
	m->power = 777;
	n = fs_ops.read("/AD.0900F8FF6677E2/power", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, n > 0 ? n : 0), "777");

	// a quick restart within the hour: it goes on where it was
	m->power_total += 40;
	// today up to now and yesterday, for the web page
	int today, yest;
	bool tp, yp;
	m->meter_days(today, tp, yest, yp, t + 5400 + 30);
	EXPECT_EQ(today, 40);
	EXPECT_FALSE(tp);
	EXPECT_EQ(yest, 130);
	EXPECT_TRUE(yp);	// counted from 22:30 only
	// a day later neither is known any more
	m->meter_days(today, tp, yest, yp, t + 5400 + 2 * 86400);
	EXPECT_EQ(today, -1);
	EXPECT_EQ(yest, -1);
	json j = m->to_json();
	Ard_i2c r;
	r.from_json(j);
	r.saved_at = t + 5400 + 60;
	r.energy_tick(t + 5400 + 90);
	EXPECT_FALSE(r.hour_partial);
	r.power_total += 10;
	r.energy_tick(t + 9000 + 1);
	EXPECT_EQ(r.last_hour_wh, 50);
	EXPECT_EQ(r.last_day_wh, 130);
	// yesterday's value survives the restart with its date
	r.meter_days(today, tp, yest, yp, t + 9000 + 1);
	EXPECT_EQ(yest, 130);

	// down for an hour: the hour saved is too old to count, the
	// running one is partial
	Ard_i2c late;
	late.from_json(j);
	late.saved_at = t + 5400 + 60;
	late.energy_tick(t + 9000 + 3600 + 5);
	EXPECT_EQ(late.last_hour_wh, 30);
	EXPECT_TRUE(late.hour_partial);
}

TEST_F(FsTest, ArduinoPower) {
	char buf[32];
	int res;
	struct stat st;

	ow.update_device(1, "AD.0900F8FF6677E2");
	ow.update_data();
	ow.begin();
	Ard_i2c* arduino = (Ard_i2c*)ow.find(1, 9, 0xAD);
	ASSERT_NE(arduino, nullptr);

	res = fs_ops.getattr("/AD.0900F8FF6677E2/power_total", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));

	// power and power_total are only updated from interrupt() on real
	// hardware, preset them the way it would
	arduino->power = 0;
	arduino->power_total = 0;
	res = fs_ops.read("/AD.0900F8FF6677E2/power", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 1);
	EXPECT_STREQ(buf, "0");
	res = fs_ops.read("/AD.0900F8FF6677E2/power_total", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 1);
	EXPECT_STREQ(buf, "0");

	arduino->power = 1800;
	arduino->power_total = 4242;
	res = fs_ops.read("/AD.0900F8FF6677E2/power", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 4);
	EXPECT_STREQ(buf, "1800");
	// "power" must not also match "power_total" and vice versa
	res = fs_ops.read("/AD.0900F8FF6677E2/power_total", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 4);
	EXPECT_STREQ(buf, "4242");

	// power_total is a counter that survives a restart, power is not
	json j = arduino->to_json();
	EXPECT_EQ(j["power_total"], 4242);
	EXPECT_FALSE(j.contains("power"));
	Ard_i2c restored;
	restored.from_json(j);
	EXPECT_EQ(restored.power_total, 4242);
	EXPECT_EQ(restored.power, 0);

	// power_total can be set, e.g. to the meter's reading (Wh)
	res = fs_ops.write("/AD.0900F8FF6677E2/power_total", "123456\n", 7, 0, nullptr);
	EXPECT_EQ(res, 7);
	res = fs_ops.read("/AD.0900F8FF6677E2/power_total", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "123456");
	EXPECT_EQ(arduino->to_json()["power_total"], 123456);
	res = fs_ops.write("/AD.0900F8FF6677E2/power_total", "0", 2, 0, nullptr);
	EXPECT_EQ(res, 2);
	EXPECT_EQ(arduino->power_total, 0);
	res = fs_ops.write("/AD.0900F8FF6677E2/power_total", "99999999", 8, 0, nullptr);
	EXPECT_EQ(res, 8);
	res = fs_ops.read("/AD.0900F8FF6677E2/power_total", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "99999999");
	// rejected, the counter keeps its value
	for (const char* bad : { "-1", "abc", "", "12x", "100000000", "99999999999999999999" }) {
		res = fs_ops.write("/AD.0900F8FF6677E2/power_total", bad, strlen(bad), 0, nullptr);
		EXPECT_EQ(res, -EINVAL) << "'" << bad << "'";
	}
	EXPECT_EQ(arduino->power_total, 99999999);
	// power stays read-only
	int power_before = arduino->power;
	fs_ops.write("/AD.0900F8FF6677E2/power", "5", 1, 0, nullptr);
	EXPECT_EQ(arduino->power, power_before);

	arduino->power = 0;
	arduino->power_total = 0;
}

// volt.ALL lists all four channels, as owfs does for the aggregate
TEST_F(FsTest, Ds2450VoltAll) {
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	char buf[64] = {};
	struct stat st;

	ow.update_device(0, "20.0200F8FE66771E");
	ow.update_data();
	// the uncached read converts over the (simulated) bus, needs dev->ds
	ow.begin();
	ds2450* dev = (ds2450*)ow.find(0x200200F8FE66771E);
	ASSERT_NE(dev, nullptr);

	fs_ops.readdir("/20.0200F8FE66771E", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_NE(std::find(seen.begin(), seen.end(), "volt.ALL"), seen.end());
	// no BYTE: only bitfields have one
	EXPECT_EQ(std::find(seen.begin(), seen.end(), "volt.BYTE"), seen.end());
	EXPECT_EQ(fs_ops.getattr("/20.0200F8FE66771E/volt.ALL", &st, nullptr), 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(st.st_size, 4 * 4 + 3);

	dev->volt_a = 1.5f;
	dev->volt_b = 0.0f;
	dev->volt_c = 5.1f;
	dev->volt_d = 2.25f;
	int res = fs_ops.read("/20.0200F8FE66771E/volt.ALL", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "1.50,0.00,5.10,2.25");
	// a single channel is unchanged
	res = fs_ops.read("/20.0200F8FE66771E/volt.C", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "5.10");

	// uncached converts every channel; without I2C the ADC reads 0
	LogLevel lvl = logger.get_level();
	// the simulated bus fails the CRC checks, which is only logged
	logger.set_level(LogLevel::NONE);
	res = fs_ops.read("/uncached/20.0200F8FE66771E/volt.ALL", buf, sizeof(buf), 0, nullptr);
	logger.set_level(lvl);
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "0.00,0.00,0.00,0.00");

	// too small for four values
	EXPECT_EQ(fs_ops.read("/20.0200F8FE66771E/volt.ALL", buf, 10, 0, nullptr), -EINVAL);
}

TEST_F(FsTest, Ds2450PollNotifiesPlugins) {
	ow.update_device(0, "20.0200F8FE66771E");
	ow.update_data();
	// poll() reads the ADC, which needs dev->ds - only begin() assigns it
	ow.begin();
	ds2450* dev = (ds2450*)ow.find(0x200200F8FE66771E);
	ASSERT_NE(dev, nullptr);

	// the test fixture plugin counts ACT_DEV_CHANGE and keeps the payload
	plugins.remove("faulty");
	plugins.load(json{ { "faulty", { { "mode", "record" } } } });
	ASSERT_EQ(plugins.config_of("faulty")["changes"], 0);

	LogLevel lvl = logger.get_level();
	// the simulated bus fails the CRC checks, which is only logged
	logger.set_level(LogLevel::NONE);

	// without I2C the ADC always reads 0, so start from something else
	dev->volt_a = 3;
	EXPECT_EQ(dev->poll(), 1);
	json cfg = plugins.config_of("faulty");
	EXPECT_EQ(cfg["changes"], 1);
	EXPECT_EQ(cfg["last"]["rom"], dev->rom);
	EXPECT_EQ(cfg["last"]["type"], "ds2450");
	EXPECT_EQ(cfg["last"]["bus"], 0);
	EXPECT_EQ(cfg["last"]["volt_a"], 0);
	EXPECT_EQ(dev->volt_a, 0);

	// unchanged value: no further notification
	EXPECT_EQ(dev->poll(), 1);
	EXPECT_EQ(plugins.config_of("faulty")["changes"], 1);

	logger.set_level(lvl);
	plugins.remove("faulty");
}

/* A watchdog reset reported by the status register, through the alarm
   handling: the cached state goes back to the device and the plugins
   hear about it. */
TEST_F(FsTest, Ds2408Watchdog) {
	namespace fs = std::filesystem;
	char buf[16] = {};
	auto watchdog = [&](const std::string& rom) {
		std::memset(buf, 0, sizeof(buf));
		fs_ops.read(("/" + rom + "/watchdog").c_str(), buf, sizeof(buf), 0, nullptr);
		return std::string(buf);
	};
	// traces of the watchdog go here, not to the real $HOME
	fs::path dir = fs::temp_directory_path() / std::format("in10dfs-wdt-{}", getpid());
	std::string old_dir = ow.get_log_dir();
	ow.set_log_dir(dir.string());

	std::string rom = OwDev::canonical_rom("29.1600FDFF6677");
	ow.update_device(2, rom);
	ow.update_data();
	ow.begin();
	swHdl.begin(&ds);
	ds2408* dev = (ds2408*)ow.find(rom);
	ASSERT_NE(dev, nullptr);

	plugins.remove("faulty");
	plugins.load(json{ { "faulty", { { "mode", "record" } } } });
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// the state to restore: outputs, a PWM level, threshold, brightness
	dev->cfg[CFG_PIN_ID + 1] = CFG_OUT_PWM;
	EXPECT_EQ(dev->pio_set(0xF5), 0xAA);
	EXPECT_EQ(dev->level_set(1, 40), 0xAA);
	EXPECT_EQ(dev->threshold_set(30), 0);
	EXPECT_EQ(dev->brightness_set(50), 0);
	EXPECT_EQ(watchdog(rom), "0");

	// the alarm read reports the watchdog: restored, counted, notified
	dev->sim_stat = STAT_WATCHDOG;
	EXPECT_TRUE(swHdl.dev_alarm(2, dev->addr));
	EXPECT_FALSE(dev->watchdog_pending());
	EXPECT_EQ(watchdog(rom), "1");
	// pin 1 is PWM: its bit written as 1, the level restored on its own
	EXPECT_EQ(dev->data[PIO_OUT], 0xF7);
	EXPECT_EQ(dev->pins[1].level, 40);
	json cfg = plugins.config_of("faulty");
	EXPECT_EQ(cfg["watchdogs"], 1);
	EXPECT_EQ(cfg["last_watchdog"]["rom"], rom);
	EXPECT_EQ(cfg["last_watchdog"]["type"], "ds2408");
	EXPECT_EQ(cfg["last_watchdog"]["bus"], 2);
	EXPECT_EQ(cfg["last_watchdog"]["status"], STAT_WATCHDOG);
	EXPECT_EQ(cfg["last_watchdog"]["brightness"], 50);
	EXPECT_EQ(cfg["last_watchdog"]["threshold"], 30);

	// the restore cleared the reset flag on the device; reported again
	// (a new reset): restored again, with the outputs the restore wrote
	EXPECT_EQ(dev->sim_stat, 0);
	dev->sim_stat = STAT_WATCHDOG;
	EXPECT_TRUE(swHdl.dev_alarm(2, dev->addr));
	EXPECT_EQ(watchdog(rom), "2");
	EXPECT_EQ(dev->data[PIO_OUT], 0xF7);

	// gone: a plain alarm again, nothing restored
	dev->sim_stat = 0;
	EXPECT_TRUE(swHdl.dev_alarm(2, dev->addr));
	EXPECT_EQ(watchdog(rom), "2");
	EXPECT_EQ(plugins.config_of("faulty")["watchdogs"], 2);

	// the device does not take the restore: reported, still counted,
	// the plugins hear about it all the same (the brightness is written
	// back with or without DS2408_WDT_RESTORE, it fails here)
	dev->sim_stat = STAT_WATCHDOG;
	dev->sim_fail = true;
	dev->reg_read(true);
	EXPECT_EQ(dev->watchdog_restore(), -EAGAIN);
	EXPECT_EQ(watchdog(rom), "3");
	dev->sim_stat = STAT_WATCHDOG;
	EXPECT_TRUE(swHdl.dev_alarm(2, dev->addr));
	EXPECT_EQ(watchdog(rom), "4");
	EXPECT_EQ(plugins.config_of("faulty")["watchdogs"], 3);
	dev->sim_fail = false;
	dev->sim_stat = 0;
	dev->reg_read(true);
	// nothing pending: no restore, no event
	EXPECT_EQ(dev->watchdog_restore(), 0);
	swHdl.dev_watchdog(dev);
	EXPECT_EQ(watchdog(rom), "4");
	EXPECT_EQ(plugins.config_of("faulty")["watchdogs"], 3);

	// reset before the outputs were ever known (seen by begin()'s
	// read): levels and the rest are restored, the outputs are not
	std::string rom2 = OwDev::canonical_rom("29.1700FDFF6677");
	ow.update_device(2, rom2);
	ow.update_data();
	ds2408* dev2 = (ds2408*)ow.find(rom2);
	ASSERT_NE(dev2, nullptr);
	dev2->sim_stat = STAT_WATCHDOG;
	dev2->data[PIO_OUT] = 0x00;
	ow.begin();
	EXPECT_TRUE(dev2->watchdog_pending());
	EXPECT_EQ(dev2->watchdog_restore(), 0);
	EXPECT_EQ(dev2->data[PIO_OUT], 0x00);
	EXPECT_EQ(watchdog(rom2), "1");

	logger.set_level(lvl);
	plugins.remove("faulty");
	ow.set_log_dir(old_dir);
	fs::remove_all(dir);
}

/* A power-on reset (the devices switched on, in10dfs started later):
   found and cleared at the start, counted apart from the watchdogs, no
   warning and no trace for it. */
TEST_F(FsTest, Ds2408PowerOn) {
	namespace fs = std::filesystem;
	fs::path dir = fs::temp_directory_path() / std::format("in10dfs-pon-{}", getpid());
	std::string old_dir = ow.get_log_dir();
	ow.set_log_dir(dir.string());

	std::string rom = OwDev::canonical_rom("29.1B00FDFF6677");
	std::string rom2 = OwDev::canonical_rom("29.1C00FDFF6677");
	ow.update_device(2, rom);
	ow.update_device(2, rom2);
	ow.update_data();
	ds2408* dev = (ds2408*)ow.find(rom);
	ds2408* dev2 = (ds2408*)ow.find(rom2);
	ASSERT_NE(dev, nullptr);
	ASSERT_NE(dev2, nullptr);
	dev->sim_stat = STAT_POWER_ON;
	dev2->sim_stat = STAT_WATCHDOG;
	ow.begin();
	swHdl.begin(&ds);
	uint32_t warned = logger.warnings().count;

	EXPECT_TRUE(dev->power_on());
	EXPECT_FALSE(dev2->power_on());
	int power_on = 0;
	EXPECT_EQ(ow.resets_handle(&power_on), 2);
	EXPECT_EQ(power_on, 1);
	EXPECT_FALSE(dev->watchdog_pending());
	EXPECT_EQ(dev->sim_stat, 0);
	// the watchdog warned about, the power-on not
	EXPECT_EQ(logger.warnings().count, warned + 1);
	EXPECT_TRUE(logger.warnings().last.starts_with("Watchdog on " + rom2));
	// handled: nothing left
	EXPECT_EQ(ow.resets_handle(&power_on), 0);

	// seen by an alarm first: handled the same, the alarm goes on to
	// the switch handling
	dev->sim_stat = STAT_POWER_ON;
	EXPECT_TRUE(swHdl.dev_alarm(2, dev->addr));
	EXPECT_FALSE(dev->watchdog_pending());
	EXPECT_EQ(logger.warnings().count, warned + 1);

	ow.set_log_dir(old_dir);
	fs::remove_all(dir);
}

/* The warning a reset leaves in the log: what kind it was, how long
   since the previous one, and when the other ROM of a dual-ROM chip
   (here a ds2450 with the same serial) was last selected. */
TEST_F(FsTest, Ds2408WatchdogLog) {
	namespace fs = std::filesystem;
	fs::path dir = fs::temp_directory_path() / std::format("in10dfs-wdtlog-{}", getpid());
	std::string old_dir = ow.get_log_dir();
	ow.set_log_dir(dir.string());

	std::string rom = OwDev::canonical_rom("29.1900FDFF6677");
	std::string twin_rom = OwDev::canonical_rom("20.1900FDFF6677");
	std::string other_rom = OwDev::canonical_rom("29.1A00FDFF6677");
	ow.update_device(0, rom);
	ow.update_device(0, twin_rom);
	ow.update_device(0, other_rom);
	ow.update_data();
	ow.begin();
	swHdl.begin(&ds);
	ds2408* dev = (ds2408*)ow.find(rom);
	OwDev* twin = ow.find(twin_rom);
	ds2408* other = (ds2408*)ow.find(other_rom);
	ASSERT_NE(dev, nullptr);
	ASSERT_NE(twin, nullptr);
	ASSERT_NE(other, nullptr);
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// same serial, other family: one chip
	EXPECT_EQ(ow.twins(dev), std::vector<OwDev*>{ twin });
	EXPECT_EQ(ow.twins(twin), std::vector<OwDev*>{ dev });
	EXPECT_TRUE(ow.twins(other).empty());
	EXPECT_EQ(ds.last_select(twin->addr), std::chrono::steady_clock::time_point{});

	// a watchdog, the first one, the twin never selected
	dev->data[STAT] = STAT_WATCHDOG;
	swHdl.dev_watchdog(dev);
	EXPECT_EQ(logger.warnings().last, std::format(
		"Watchdog on {}! (status 0x88, first since start, {} last selected never)",
		rom, twin_rom));

	// a power-on reset, after the twin was used
	ds.select(twin->addr);
	EXPECT_NE(ds.last_select(twin->addr), std::chrono::steady_clock::time_point{});
	dev->data[STAT] = 0x80;
	swHdl.dev_watchdog(dev);
	// no fault: not warned about
	std::string last = logger.warnings().last;
	EXPECT_TRUE(dev->power_on());
	EXPECT_TRUE(last.starts_with("Watchdog on ")) << last;
	// a reset without the watchdog flags of 0x88 complete
	dev->data[STAT] = 0x08;
	EXPECT_FALSE(dev->power_on());
	swHdl.dev_watchdog(dev);
	last = logger.warnings().last;
	EXPECT_TRUE(last.starts_with(std::format("Reset on {}! (status 0x08, previous ", rom))) << last;
	EXPECT_NE(last.find(std::format("s ago, {} last selected ", twin_rom)), std::string::npos) << last;
	EXPECT_TRUE(last.ends_with(" s ago)")) << last;

	// no twin, nothing about one
	other->data[STAT] = STAT_WATCHDOG;
	swHdl.dev_watchdog(other);
	EXPECT_EQ(logger.warnings().last, std::format(
		"Watchdog on {}! (status 0x88, first since start)", other_rom));

	logger.set_level(lvl);
	ow.set_log_dir(old_dir);
	fs::remove_all(dir);
}

/* Old firmware raises no alarm after a watchdog reset: one seen by any
   register read - an uncached read, the ds2408 status poll - is handled
   by the device polling as the alarm handling would. */
TEST_F(FsTest, Ds2408WatchdogNoAlarm) {
	namespace fs = std::filesystem;
	char buf[16] = {};
	fs::path dir = fs::temp_directory_path() / std::format("in10dfs-wdtpoll-{}", getpid());
	std::string old_dir = ow.get_log_dir();
	ow.set_log_dir(dir.string());

	std::string rom = OwDev::canonical_rom("29.1B00FDFF6677");
	auto watchdog = [&]() {
		std::memset(buf, 0, sizeof(buf));
		fs_ops.read(("/" + rom + "/watchdog").c_str(), buf, sizeof(buf), 0, nullptr);
		return std::string(buf);
	};
	ow.update_device(1, rom);
	ow.update_data();
	ow.begin();
	swHdl.begin(&ds);
	ds2408* dev = (ds2408*)ow.find(rom);
	ASSERT_NE(dev, nullptr);
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	EXPECT_EQ(dev->pio_set(0xFE), 0xAA);

	// nothing pending: the device polling leaves it alone
	ow.dev_poll();
	EXPECT_EQ(watchdog(), "0");

	// an uncached read sees it: reported and restored with the next
	// device polling, not only with an alarm
	dev->sim_stat = STAT_WATCHDOG;
	std::memset(buf, 0, sizeof(buf));
	fs_ops.read(("/uncached/" + rom + "/BYTE").c_str(), buf, sizeof(buf), 0, nullptr);
	EXPECT_TRUE(dev->watchdog_pending());
	ow.dev_poll();
	EXPECT_FALSE(dev->watchdog_pending());
	EXPECT_EQ(watchdog(), "1");
	EXPECT_EQ(dev->data[PIO_OUT], 0xFE);
	EXPECT_TRUE(logger.warnings().last.starts_with("Watchdog on " + rom + "!"))
		<< logger.warnings().last;

	// the status poll of a ds2408 finds it by itself
	dev->sim_stat = 0;
	dev->reg_read(false);
	dev->sim_stat = STAT_WATCHDOG;
	EXPECT_EQ(fs_ops.write(("/" + rom + "/poll").c_str(), "1", 1, 0, nullptr), 1);
	ow.dev_poll();
	EXPECT_EQ(watchdog(), "2");
	EXPECT_FALSE(dev->watchdog_pending());

	dev->sim_stat = 0;
	fs_ops.write(("/" + rom + "/poll").c_str(), "0", 1, 0, nullptr);
	logger.set_level(lvl);
	ow.set_log_dir(old_dir);
	fs::remove_all(dir);
}

/* An uncached PIO or sensed read goes to the device, as BYTE does: the
   device may have switched by itself (its own timer) */
TEST_F(FsTest, Ds2408UncachedRead) {
	char buf[32] = {};
	std::string rom = OwDev::canonical_rom("29.1C00FDFF6677");
	auto rd = [&](const std::string& path) {
		std::memset(buf, 0, sizeof(buf));
		fs_ops.read(path.c_str(), buf, sizeof(buf), 0, nullptr);
		return std::string(buf);
	};
	// what the device answers to F0 88 00: 8 registers and their CRC16
	auto answer = [](uint8_t ls, uint8_t out, uint8_t latch) {
		const uint8_t cmd[3] = { 0xF0, 0x88, 0x00 };
		std::array<uint8_t, 10> a = { ls, out, latch, 0xff, 0x00, 0x00, 0xff, 0xff, 0, 0 };
		uint16_t crc = ~DS2482::crc16(a.data(), 8, DS2482::crc16(cmd, 3, 0));
		a[8] = crc & 0xff;
		a[9] = crc >> 8;
		return a;
	};
	ow.update_device(1, rom);
	ow.update_data();
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(rom);
	ASSERT_NE(dev, nullptr);
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// PIO.3 on (active low)
	EXPECT_EQ(dev->pio_set(0xF7), 0xAA);
	EXPECT_EQ(rd("/" + rom + "/PIO.3"), "1");

	// the device switched it off by itself: only an uncached read sees it
	dev->sim_reads = { answer(0xFF, 0xFF, 0x00) };
	EXPECT_EQ(rd("/" + rom + "/PIO.3"), "1");
	EXPECT_EQ(dev->sim_reads.size(), 1u);
	EXPECT_EQ(rd("/uncached/" + rom + "/PIO.3"), "0");
	EXPECT_TRUE(dev->sim_reads.empty());
	EXPECT_EQ(rd("/" + rom + "/PIO.3"), "0");
	// and the aggregates: PIO.0 switched on by the device
	dev->sim_reads = { answer(0xFE, 0xFE, 0x00) };
	EXPECT_EQ(rd("/uncached/" + rom + "/PIO.BYTE"), "1");
	EXPECT_TRUE(dev->sim_reads.empty());

	// sensed: the logic state as read now
	dev->sim_reads = { answer(0xF7, 0xFF, 0x00) };
	EXPECT_EQ(rd("/" + rom + "/sensed.3"), "1");
	EXPECT_EQ(rd("/uncached/" + rom + "/sensed.3"), "0");
	EXPECT_TRUE(dev->sim_reads.empty());
	dev->sim_reads = { answer(0x5A, 0xFF, 0x00) };
	EXPECT_EQ(rd("/uncached/" + rom + "/sensed.BYTE"), "90");
	EXPECT_TRUE(dev->sim_reads.empty());
	EXPECT_EQ(rd("/" + rom + "/sensed.BYTE"), "90");

	logger.set_level(lvl);
}

/* A register read failing its CRC, as a slave slipping a time slot
   makes it up: read again, never taken as is, in particular not for a
   watchdog. */
/* The firmware update through the "firmware" file: the application
   asked into its bootloader, the image written, its status readable,
   the device busy for everything else meanwhile. The bootloader is
   the fake of fw_fake.h. */
struct FwForward : public FwLink {
	FakeBl* bl;
	// BL_CMD_EXIT answered with no application
	bool exit_fails = false;
	explicit FwForward(FakeBl* b) : bl(b) {}
	int info(BlInfo& i) override { return bl->info(i); }
	int write_page(uint16_t a, const uint8_t* d, size_t n) override { return bl->write_page(a, d, n); }
	int read_page(uint16_t a, uint8_t* d, size_t n) override { return bl->read_page(a, d, n); }
	int exit() override { return exit_fails ? -ENOEXEC : bl->exit(); }
};

TEST_F(FsTest, Ds2408Firmware) {
	namespace fs = std::filesystem;
	std::string rom = OwDev::canonical_rom("29.2000FDFF6677");
	std::string fw_file = "/" + rom + "/firmware";
	fs::path dir = fs::temp_directory_path() / std::format("in10dfs-fwdev-{}", getpid());
	char buf[128] = {};
	auto status = [&]() {
		std::memset(buf, 0, sizeof(buf));
		fs_ops.read(fw_file.c_str(), buf, sizeof(buf), 0, nullptr);
		return std::string(buf);
	};
	FakeBl bl;
	bool exit_fails = false;
	std::atomic<bool> go{false};
	auto old_link = ds2408::fw_link;
	ds2408::fw_link = [&](ds2408&) {
		auto l = std::make_unique<FwForward>(&bl);
		l->exit_fails = exit_fails;
		return l;
	};
	// the application runs: no bootloader answers until it is entered
	bl.info_fails = 1;
	bl.on_write = [&]() {
		while (!go)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	};
	std::vector<uint8_t> image(300);
	for (size_t i = 0; i < image.size(); i++)
		image[i] = (uint8_t)(i + 7);
	fs::create_directories(dir);
	{
		std::ofstream f(dir / "fw.bin", std::ios::binary);
		f.write((const char*)image.data(), image.size());
	}
	std::string path = (dir / "fw.bin").string() + "\n";
	auto update = [&]() {
		return fs_ops.write(fw_file.c_str(), path.c_str(), path.size(), 0, nullptr);
	};
	ow.update_device(0, rom);
	ow.update_data();
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(rom);
	ASSERT_NE(dev, nullptr);
	auto wait_done = [&]() {
		for (int i = 0; i < 500 && dev->fw_updating(); i++)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return !dev->fw_updating();
	};
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	std::vector<std::string> seen;
	auto listed = [&]() {
		seen.clear();
		fs_ops.readdir(("/" + rom).c_str(), &seen, [](void* b, const char* name,
				const struct stat*, off_t, enum fuse_fill_dir_flags) {
			static_cast<std::vector<std::string>*>(b)->push_back(name);
			return 0;
		}, 0, nullptr, (enum fuse_readdir_flags)0);
		return std::find(seen.begin(), seen.end(), "firmware") != seen.end();
	};

	// only with FEAT_BL cleared on a firmware new enough to set it
	dev->cfg[CFG_FEAT_ID] = 0xff;
	dev->cfg[CFG_VERS_ID] = 1;
	dev->cfg[CFG_VERS_ID + 1] = 10;
	EXPECT_FALSE(listed());
	EXPECT_EQ(fs_ops.read(fw_file.c_str(), buf, sizeof(buf), 0, nullptr), -ENOENT);
	EXPECT_EQ(update(), -ENOENT);
	EXPECT_FALSE(dev->fw_updating());
	dev->cfg[CFG_FEAT_ID] = (uint8_t)~FEAT_BL;
	dev->cfg[CFG_VERS_ID + 1] = 8;
	EXPECT_FALSE(listed());
	dev->cfg[CFG_VERS_ID + 1] = 9;
	EXPECT_TRUE(listed());

	EXPECT_EQ(status(), "idle\n");
	struct stat st;
	EXPECT_EQ(fs_ops.getattr(fw_file.c_str(), &st, nullptr), 0);
	EXPECT_EQ(st.st_size, 5);
	// no file name at all
	EXPECT_EQ(fs_ops.write(fw_file.c_str(), " \n", 2, 0, nullptr), -EINVAL);
	// a file that is not there: the answer of the write
	std::string none = (dir / "none.hex").string();
	EXPECT_EQ(fs_ops.write(fw_file.c_str(), none.c_str(), none.size(), 0, nullptr), -ENOENT);
	EXPECT_EQ(status().rfind("error: cannot open", 0), 0u) << status();
	EXPECT_FALSE(dev->fw_updating());
	// the status cut to what the reader asked for
	EXPECT_EQ(fs_ops.read(fw_file.c_str(), buf, 6, 0, nullptr), 5);

	EXPECT_EQ(update(), (int)path.size());
	// held in its first page write: busy for all else
	EXPECT_TRUE(dev->fw_updating());
	EXPECT_EQ(update(), -EBUSY);
	EXPECT_EQ(fs_ops.read(("/" + rom + "/BYTE").c_str(), buf, sizeof(buf), 0, nullptr), -EBUSY);
	EXPECT_EQ(fs_ops.write(("/" + rom + "/PIO.0").c_str(), "1", 1, 0, nullptr), -EBUSY);
	EXPECT_EQ(dev->pio_set(0x0f), 0xff);
	EXPECT_EQ(dev->reg_read(false), 0);
	EXPECT_EQ(dev->latch_reset(), 0xff);
	EXPECT_EQ(dev->cfg_read(), -1);
	EXPECT_EQ(dev->cfg_write(dev->cfg), -1);
	EXPECT_EQ(dev->custom_cmd(0, TMR_TYPE_ON, 0, 0), 0xff);
	go = true;
	EXPECT_TRUE(wait_done());
	EXPECT_EQ(status(), "done, 300 bytes\n");
	EXPECT_EQ(dev->sim_bl_enters, 1);
	EXPECT_TRUE(bl.exited);
	EXPECT_TRUE(bl.erased_first);
	EXPECT_EQ(std::memcmp(bl.flash.data(), image.data(), image.size()), 0);
	EXPECT_GT(fs_ops.read(("/" + rom + "/BYTE").c_str(), buf, sizeof(buf), 0, nullptr), 0);

	// again, the device still in its bootloader: not entered once more;
	// a page failing for good breaks it off
	bl.writes.clear();
	bl.fail_writes = { 1, 2, 3 };
	EXPECT_EQ(update(), (int)path.size());
	EXPECT_TRUE(wait_done());
	EXPECT_EQ(dev->sim_bl_enters, 1);
	EXPECT_EQ(status().rfind("error: page 0x0080", 0), 0u) << status();
	EXPECT_NE(status().find("stays in its bootloader"), std::string::npos) << status();
	bl.fail_writes.clear();

	// written, but the application does not start
	exit_fails = true;
	EXPECT_EQ(update(), (int)path.size());
	EXPECT_TRUE(wait_done());
	EXPECT_EQ(status().rfind("error: the application does not start", 0), 0u) << status();
	exit_fails = false;

	// neither the application nor a bootloader answers
	bl.answers = false;
	EXPECT_EQ(update(), (int)path.size());
	EXPECT_TRUE(wait_done());
	EXPECT_EQ(dev->sim_bl_enters, 2);
	EXPECT_EQ(status(), "error: no bootloader answers\n");

	// the bootloader answers the second time it is asked after the
	// enter (the first info() is the one before it): FW_INFO_TRIES
	bl.answers = true;
	bl.info_fails = 2;
	EXPECT_EQ(update(), (int)path.size());
	EXPECT_TRUE(wait_done());
	EXPECT_EQ(status().rfind("done", 0), 0u) << status();
	// not the third time: the error
	bl.info_fails = 1 + FW_INFO_TRIES;
	EXPECT_EQ(update(), (int)path.size());
	EXPECT_TRUE(wait_done());
	EXPECT_EQ(status(), "error: no bootloader answers\n");

	ds2408::fw_link = old_link;
	fs::remove_all(dir);
	logger.set_level(lvl);
}

/* The bootloader link over the bus, as the update uses it by default:
   the simulated bus has no device on it, every answer is zeros and so
   fails its CRC. */
TEST_F(FsTest, Ds2408FwBusLink) {
	std::string rom = OwDev::canonical_rom("29.2100FDFF6677");
	ow.update_device(0, rom);
	ow.update_data();
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(rom);
	ASSERT_NE(dev, nullptr);
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	std::unique_ptr<FwLink> link = ds2408::fw_link(*dev);
	ASSERT_NE(link, nullptr);
	BlInfo info;
	uint8_t page[16] = { 1, 2, 3 };
	EXPECT_EQ(link->info(info), -EIO);
	// why, for the log: the bytes as read
	EXPECT_EQ(link->why, "INFO CRC wrong: 00 00 00 00 00 00 00 00 00 00 00 00 00") << link->why;
	EXPECT_EQ(link->write_page(0x80, page, sizeof(page)), -EIO);
	EXPECT_EQ(link->read_page(0x80, page, sizeof(page)), -EIO);
	EXPECT_EQ(link->exit(), -EIO);
	logger.set_level(lvl);
}

/* The error answers of the writes: the device failing the command,
   numbers out of range, pins that are none */
TEST_F(FsTest, Ds2408WriteErrors) {
	std::string rom = OwDev::canonical_rom("29.2200FDFF6677");
	std::string base = "/" + rom + "/";
	auto wr = [&](const char* leaf, const char* val) {
		return fs_ops.write((base + leaf).c_str(), val, std::strlen(val), 0, nullptr);
	};
	ow.update_device(0, rom);
	ow.update_data();
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(rom);
	ASSERT_NE(dev, nullptr);
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	dev->cfg[CFG_FEAT_ID] = (uint8_t)~FEAT_TIMER;
	dev->cfg[CFG_VERS_ID] = 1;
	dev->cfg[CFG_VERS_ID + 1] = 10;
	dev->cfg[CFG_PIN_ID + 2] = CFG_OUT_PWM;

	// beyond an int
	EXPECT_EQ(wr("BYTE", "99999999999"), -EINVAL);
	EXPECT_EQ(wr("PIO.BYTE", "99999999999"), -EINVAL);
	EXPECT_EQ(wr("brightness", "99999999999"), -EINVAL);
	EXPECT_EQ(wr("extport", "0x100000000 0"), -EINVAL);
	EXPECT_EQ(wr("level.2", "abc"), -EINVAL);
	EXPECT_EQ(wr("level.2", "99999999999"), -EINVAL);
	EXPECT_EQ(wr("level.2", "101"), -EINVAL);
	// .ALL with blanks around the bits
	EXPECT_EQ(wr("PIO.ALL", " 1, 1,1,1,1,1,1 ,1 "), 19);

	// the device does not confirm the command
	dev->sim_fail = true;
	EXPECT_EQ(wr("threshold", "10"), -EAGAIN);
	EXPECT_EQ(wr("brightness", "10"), -EAGAIN);
	EXPECT_EQ(wr("extport", "0x30 0"), -EAGAIN);
	EXPECT_EQ(wr("level.2", "50"), -EAGAIN);
	EXPECT_EQ(dev->pin_switch(2, ON), (uint8_t)-1);
	dev->sim_fail = false;

	// a latch set: cleared on the device as well
	dev->data[PIO_LATCH] = 0x04;
	EXPECT_EQ(wr("latch.2", "1"), 1);
	EXPECT_EQ(dev->data[PIO_LATCH], 0);

	// no pin
	EXPECT_EQ(dev->pin_label(-1), "?");
	EXPECT_EQ(dev->role(8), PinRole::none);
	EXPECT_EQ(dev->room(8), "");
	EXPECT_FALSE(dev->pin_is_output(8));
	EXPECT_FALSE(dev->pin_is_on(8));
	EXPECT_EQ(dev->role_switch(PinRole::none, true), 0);
	logger.set_level(lvl);
}

TEST_F(FsTest, Ds2408RegReadCrc) {
	char buf[16] = {};
	std::string rom = OwDev::canonical_rom("29.1800FDFF6677");
	auto crc_errors = [&]() {
		std::memset(buf, 0, sizeof(buf));
		fs_ops.read(("/" + rom + "/crc_errors").c_str(), buf, sizeof(buf), 0, nullptr);
		return std::string(buf);
	};
	ow.update_device(2, rom);
	ow.update_data();
	ow.begin();
	swHdl.begin(&ds);
	ds2408* dev = (ds2408*)ow.find(rom);
	ASSERT_NE(dev, nullptr);
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);

	// as read from 29.0402FBFD66778F: one bit lost at the activity
	// latch shifts all after it, the status claims a reset (0x81)
	const std::array<uint8_t, 10> slipped =
		{ 0xfd, 0xfd, 0x85, 0x7f, 0x00, 0x81, 0x82, 0x7f, 0x37, 0xc1 };
	// the read without the slip
	const std::array<uint8_t, 10> good =
		{ 0xfd, 0xfd, 0x0a, 0xff, 0x00, 0x02, 0x05, 0xff, 0x6e, 0x82 };
	// no answer at all
	std::array<uint8_t, 10> none;
	none.fill(0xff);
	EXPECT_EQ(crc_errors(), "0");

	// read again, the good one is taken
	dev->sim_reads = { slipped, good };
	EXPECT_EQ(dev->reg_read(false), 0xAA);
	EXPECT_TRUE(dev->sim_reads.empty());
	EXPECT_EQ(crc_errors(), "1");
	EXPECT_EQ(dev->last_latch, 0x0a);
	EXPECT_EQ(dev->data[STAT], 0x02);
	EXPECT_EQ(dev->data[PIO_TIME], 0x05);
	EXPECT_FALSE(dev->watchdog_pending());
	// marked in the trace, with the status it claimed (bus 2: d)
	std::vector<char> vcd(DS2482::log_size());
	int n = ds.log_dump(vcd.data(), vcd.size());
	ASSERT_GT(n, 0);
	EXPECT_NE(std::string(vcd.data(), n).find("b01000101 a\nb10000001 d\n"),
		std::string::npos);

	// every try (REG_RETRY - 1) fails: nothing taken, the latches are
	// not reset on the device, no watchdog
	uint8_t before[10];
	std::memcpy(before, dev->data, sizeof(before));
	dev->sim_reads.assign(19, slipped);
	EXPECT_EQ(dev->reg_read(true), 0);
	EXPECT_TRUE(dev->sim_reads.empty());
	EXPECT_EQ(crc_errors(), "20");
	EXPECT_EQ(std::memcmp(dev->data, before, sizeof(before)), 0);
	EXPECT_FALSE(dev->watchdog_pending());

	// the same through the alarm handling: no watchdog, no latches
	dev->sim_reads.assign(19, slipped);
	EXPECT_TRUE(swHdl.dev_alarm(2, dev->addr));
	EXPECT_EQ(crc_errors(), "39");
	EXPECT_EQ(dev->wdt_count, 0u);
	EXPECT_EQ(dev->latched, 0);

	// no answer is not a CRC error, read again as before
	dev->sim_reads = { none, good };
	EXPECT_EQ(dev->reg_read(false), 0xAA);
	EXPECT_EQ(crc_errors(), "39");
	EXPECT_EQ(dev->data[STAT], 0x02);

	// the simulated bus answers with a good CRC by itself
	EXPECT_EQ(dev->reg_read(false), 0xAA);
	EXPECT_EQ(crc_errors(), "39");

	logger.set_level(lvl);
}

TEST_F(FsTest, Ds2408WriteCfg) {
	char buf[128];
	int res;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// cfg_write() needs dev->ds; only begin() assigns it
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	std::memset(dev->cfg, 0, DS2408_CFG_SIZE);

	// hex bytes, any white space, upper or lower case, one or two digits
	const char* in = "a5 1 \n21  FF\n";
	res = fs_ops.write("/29.0701F8FE6677F4/cfg", in, strlen(in), 0, nullptr);
	EXPECT_EQ(res, (int)strlen(in));
	EXPECT_EQ(dev->cfg[0], 0xA5);
	EXPECT_EQ(dev->cfg[1], 0x01);
	EXPECT_EQ(dev->cfg[2], 0x21);
	EXPECT_EQ(dev->cfg[3], 0xFF);
	// the rest is left alone
	EXPECT_EQ(dev->cfg[4], 0x00);

	res = fs_ops.read("/29.0701F8FE6677F4/cfg", buf, sizeof(buf), 0, nullptr);
	EXPECT_GT(res, 0);
	EXPECT_EQ(std::string(buf).substr(0, 12), "A5 01 21 FF ");

	// what r_cfg() prints can be written back unchanged
	std::string all(buf);
	res = fs_ops.write("/29.0701F8FE6677F4/cfg", all.c_str(), all.size(), 0, nullptr);
	EXPECT_EQ(res, (int)all.size());
	EXPECT_EQ(dev->cfg[3], 0xFF);

	// rejected, and the cached cfg stays as it was
	const char* bad[] = { "", "  \n", "0x10", "100", "1g", "-1", "10,20" };
	for (const char* b : bad) {
		res = fs_ops.write("/29.0701F8FE6677F4/cfg", b, strlen(b), 0, nullptr);
		EXPECT_EQ(res, -EINVAL) << "input '" << b << "'";
	}
	std::string too_many;
	for (int i = 0; i <= DS2408_CFG_SIZE; i++)
		too_many += "01 ";
	res = fs_ops.write("/29.0701F8FE6677F4/cfg", too_many.c_str(), too_many.size(), 0, nullptr);
	EXPECT_EQ(res, -EINVAL);
	EXPECT_EQ(dev->cfg[0], 0xA5);
	EXPECT_EQ(dev->cfg[1], 0x01);
}

TEST_F(FsTest, Ds2408PinNames) {
	char buf[64];
	int res;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	// start from the defaults whatever earlier tests wrote
	for (int i = 0; i < 8; i++) {
		std::string path = "/29.0701F8FE6677F4/pin." + std::to_string(i) + "/name";
		fs_ops.write(path.c_str(), "", 0, 0, nullptr);
	}

	res = fs_ops.read("/29.0701F8FE6677F4/pin.3/name", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 5);
	EXPECT_STREQ(buf, "PIO.3");

	// a shell "echo Kitchen > .../name" ends in a newline, which is dropped
	res = fs_ops.write("/29.0701F8FE6677F4/pin.3/name", "Kitchen\n", 8, 0, nullptr);
	EXPECT_EQ(res, 8);
	res = fs_ops.read("/29.0701F8FE6677F4/pin.3/name", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 7);
	EXPECT_STREQ(buf, "Kitchen");
	// other pins keep their default, the device its own name
	fs_ops.read("/29.0701F8FE6677F4/pin.4/name", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "PIO.4");
	EXPECT_NE(dev->name, "Kitchen");

	// longest allowed name, and one too long, which changes nothing
	std::string longest(PIN_NAME_MAX, 'x');
	res = fs_ops.write("/29.0701F8FE6677F4/pin.5/name", longest.c_str(), longest.size(), 0, nullptr);
	EXPECT_EQ(res, PIN_NAME_MAX);
	fs_ops.read("/29.0701F8FE6677F4/pin.5/name", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf), longest);
	std::string too_long(PIN_NAME_MAX + 1, 'y');
	res = fs_ops.write("/29.0701F8FE6677F4/pin.5/name", too_long.c_str(), too_long.size(), 0, nullptr);
	EXPECT_EQ(res, -EINVAL);
	fs_ops.read("/29.0701F8FE6677F4/pin.5/name", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf), longest);

	// stored with the device config and restored from it
	json j = dev->to_json();
	ASSERT_TRUE(j["pins"].is_array());
	EXPECT_EQ(j["pins"].size(), 8u);
	EXPECT_EQ(j["pins"][3]["name"], "Kitchen");
	EXPECT_EQ(j["pins"][4]["name"], "");
	EXPECT_FALSE(j.contains("pin_names"));
	ds2408 restored;
	restored.from_json(j);
	json r = restored.to_json();
	EXPECT_EQ(r["pins"], j["pins"]);

	// configs without any pin data, or a shorter list, load fine
	json old = j;
	old.erase("pins");
	ds2408 legacy;
	EXPECT_NO_THROW(legacy.from_json(old));
	EXPECT_EQ(legacy.to_json()["pins"][3]["name"], "");
	// older configs only had pin_names
	old["pin_names"] = { "Door", "Hall" };
	ds2408 partial;
	EXPECT_NO_THROW(partial.from_json(old));
	EXPECT_EQ(partial.to_json()["pins"][1]["name"], "Hall");
	EXPECT_EQ(partial.to_json()["pins"][2]["name"], "");

	// an empty write resets the default name
	res = fs_ops.write("/29.0701F8FE6677F4/pin.3/name", "\n", 1, 0, nullptr);
	EXPECT_EQ(res, 1);
	fs_ops.read("/29.0701F8FE6677F4/pin.3/name", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "PIO.3");
	fs_ops.write("/29.0701F8FE6677F4/pin.5/name", "", 0, 0, nullptr);
}

/* once per device: the pins with func BTN and no role become buttons */
TEST_F(FsTest, Ds2408AutoRoles) {
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	json saved = dev->to_json();

	json j = saved;
	j.erase("roles_auto");
	for (int i = 0; i < 8; i++) {
		j["cfg"][CFG_PIN_ID + i] = CFG_OUT_LOW;
		j["pins"][i]["role"] = "none";
	}
	j["cfg"][CFG_PIN_ID + 1] = 0x10;
	j["cfg"][CFG_PIN_ID + 2] = 0x10;
	j["pins"][2]["role"] = "motion";
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	dev->from_json(j);
	EXPECT_EQ(dev->role(1), PinRole::button);
	EXPECT_EQ(dev->role(2), PinRole::motion);	// a role set stays
	EXPECT_EQ(dev->role(0), PinRole::none);		// an output
	json k = dev->to_json();
	EXPECT_TRUE(k.value("roles_auto", false));

	// done: a role cleared afterwards stays cleared
	k["pins"][1]["role"] = "none";
	dev->from_json(k);
	EXPECT_EQ(dev->role(1), PinRole::none);

	// an unknown config (never read) waits for a known one
	j["cfg"] = json::array();
	for (int i = 0; i < DS2408_CFG_SIZE; i++)
		j["cfg"].push_back(0xff);
	dev->from_json(j);
	EXPECT_EQ(dev->role(1), PinRole::none);
	EXPECT_FALSE(dev->to_json().value("roles_auto", false));
	logger.set_level(lvl);

	// back as before, without a run on the restored config
	saved["roles_auto"] = true;
	dev->from_json(saved);
}

/* a pin without a room of its own is in the device's room, not stored */
TEST_F(FsTest, Ds2408PinRoomFromDevice) {
	char buf[64] = {};

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	json saved = dev->to_json();
	saved["roles_auto"] = true;

	json j = saved;
	for (int i = 0; i < 8; i++) {
		j["pins"][i]["role"] = "none";
		j["pins"][i]["room"] = "";
	}
	j["pins"][3]["role"] = "motion";
	j["pins"][4]["role"] = "light";
	j["pins"][4]["room"] = "kitchen";
	j["room"] = "hall";
	dev->from_json(j);

	EXPECT_EQ(dev->room(3), "hall");
	EXPECT_EQ(dev->pin_info(3).room, "hall");
	EXPECT_EQ(dev->room(4), "kitchen");	// its own stays
	// the pin's file and the saved config keep its own (none)
	EXPECT_EQ(fs_ops.read("/29.0701F8FE6677F4/pin.3/room", buf, sizeof(buf), 0, nullptr), 0);
	EXPECT_EQ(dev->to_json()["pins"][3]["room"], "");
	// a room lists the pins in use only, not the unused ones
	std::vector<PinInfo> in;
	dev->room_pins_get(in, "hall");
	ASSERT_EQ(in.size(), 1u);
	EXPECT_EQ(in[0].pin, 3);
	in.clear();
	dev->room_pins_get(in, "kitchen");
	ASSERT_EQ(in.size(), 1u);
	EXPECT_EQ(in[0].pin, 4);

	dev->from_json(saved);
}

TEST_F(FsTest, Ds2408PinRoleRoom) {
	char buf[64];
	int res;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	for (int i = 0; i < 8; i++) {
		std::string base = "/29.0701F8FE6677F4/pin." + std::to_string(i);
		fs_ops.write((base + "/role").c_str(), "", 0, 0, nullptr);
		fs_ops.write((base + "/room").c_str(), "", 0, 0, nullptr);
	}

	struct stat st;
	res = fs_ops.getattr("/29.0701F8FE6677F4/pin.2/role", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	res = fs_ops.getattr("/29.0701F8FE6677F4/pin.2/room", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));

	// defaults
	res = fs_ops.read("/29.0701F8FE6677F4/pin.2/role", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 4);
	EXPECT_STREQ(buf, "none");
	res = fs_ops.read("/29.0701F8FE6677F4/pin.2/room", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_EQ(dev->role(2), PinRole::none);

	// any case, trailing newline dropped
	res = fs_ops.write("/29.0701F8FE6677F4/pin.2/role", "Light\n", 6, 0, nullptr);
	EXPECT_EQ(res, 6);
	res = fs_ops.read("/29.0701F8FE6677F4/pin.2/role", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 5);
	EXPECT_STREQ(buf, "light");
	EXPECT_EQ(dev->role(2), PinRole::light);
	EXPECT_EQ(dev->role(3), PinRole::none);
	// unknown roles are refused and change nothing
	res = fs_ops.write("/29.0701F8FE6677F4/pin.2/role", "lamp\n", 5, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);
	EXPECT_EQ(dev->role(2), PinRole::light);
	// every role reads back as written
	for (int i = (int)PinRole::none; i <= (int)PinRole::motion; i++) {
		const char* name = pin_role_str((PinRole)i);
		res = fs_ops.write("/29.0701F8FE6677F4/pin.4/role", name, std::strlen(name), 0, nullptr);
		EXPECT_EQ(res, (int)std::strlen(name));
		fs_ops.read("/29.0701F8FE6677F4/pin.4/role", buf, sizeof(buf), 0, nullptr);
		EXPECT_STREQ(buf, name);
	}

	// a room name is kept in lower case
	res = fs_ops.write("/29.0701F8FE6677F4/pin.2/room", "Kitchen\n", 8, 0, nullptr);
	EXPECT_EQ(res, 8);
	res = fs_ops.read("/29.0701F8FE6677F4/pin.2/room", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 7);
	EXPECT_STREQ(buf, "kitchen");
	EXPECT_EQ(dev->room(2), "kitchen");
	EXPECT_EQ(dev->room(3), "");
	std::string too_long(PIN_NAME_MAX + 1, 'y');
	res = fs_ops.write("/29.0701F8FE6677F4/pin.2/room", too_long.c_str(), too_long.size(), 0, nullptr);
	EXPECT_EQ(res, -EINVAL);
	// only letters, digits, - and _: it is a path element of /rooms
	for (const char* bad : { "living room", "a/b", "k\xc3\xbc" "che", "a.b" }) {
		res = fs_ops.write("/29.0701F8FE6677F4/pin.2/room", bad, std::strlen(bad), 0, nullptr);
		EXPECT_EQ(res, -EINVAL) << bad;
	}
	EXPECT_EQ(dev->room(2), "kitchen");
	res = fs_ops.write("/29.0701F8FE6677F4/pin.4/room", "Living_Room-2", 13, 0, nullptr);
	EXPECT_EQ(res, 13);
	EXPECT_EQ(dev->room(4), "living_room-2");

	// stored with the device config and restored from it
	json j = dev->to_json();
	EXPECT_EQ(j["pins"][2]["role"], "light");
	EXPECT_EQ(j["pins"][2]["room"], "kitchen");
	EXPECT_EQ(j["pins"][3]["role"], "none");
	ds2408 restored;
	restored.from_json(j);
	EXPECT_EQ(restored.role(2), PinRole::light);
	EXPECT_EQ(restored.room(2), "kitchen");
	// an older config's free text room is made a room name
	json old = j;
	old["pins"][2]["room"] = "Living Room";
	old["pins"][4]["room"] = "a/b";
	ds2408 older;
	older.from_json(old);
	EXPECT_EQ(older.room(2), "living_room");
	EXPECT_EQ(older.room(4), "");
	// a hand-edited config with an unknown role or missing fields loads
	j["pins"][2]["role"] = "lamp";
	j["pins"][3].erase("room");
	ds2408 edited;
	EXPECT_NO_THROW(edited.from_json(j));
	EXPECT_EQ(edited.role(2), PinRole::none);
	EXPECT_EQ(edited.room(2), "kitchen");
	EXPECT_EQ(edited.room(3), "");

	// empty writes reset both
	fs_ops.write("/29.0701F8FE6677F4/pin.2/role", "\n", 1, 0, nullptr);
	fs_ops.write("/29.0701F8FE6677F4/pin.2/room", "\n", 1, 0, nullptr);
	fs_ops.write("/29.0701F8FE6677F4/pin.4/role", "", 0, 0, nullptr);
	fs_ops.write("/29.0701F8FE6677F4/pin.4/room", "", 0, 0, nullptr);
	EXPECT_EQ(dev->role(2), PinRole::none);
	EXPECT_EQ(dev->room(2), "");
}

// /role lists the pins by role across devices, and switches them
TEST_F(FsTest, RoleDirs) {
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	auto has = [&](const char* n) {
		return std::find(seen.begin(), seen.end(), n) != seen.end();
	};
	const std::string rom = "29.0701F8FE6677F4";
	const std::string base = "/" + rom;
	char buf[256];
	struct stat st;
	int res;

	ow.update_device(1, rom);
	ow.update_data();
	// switching goes over the (simulated) bus, which needs dev->ds
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	for (int i = 0; i < 8; i++) {
		std::string pin = base + "/pin." + std::to_string(i);
		fs_ops.write((pin + "/role").c_str(), "", 0, 0, nullptr);
		fs_ops.write((pin + "/room").c_str(), "", 0, 0, nullptr);
		fs_ops.write((pin + "/name").c_str(), "", 0, 0, nullptr);
	}
	// 2, 3 lights, 4 a socket, 5 an input, all outputs off
	dev->cfg[CFG_PIN_ID + 2] = CFG_OUT_LOW;
	dev->cfg[CFG_PIN_ID + 3] = CFG_OUT_LOW;
	dev->cfg[CFG_PIN_ID + 4] = CFG_OUT_LOW;
	dev->cfg[CFG_PIN_ID + 5] = CFG_PASS;
	dev->data[PIO_OUT] = 0xff;
	fs_ops.write((base + "/pin.2/role").c_str(), "light", 5, 0, nullptr);
	fs_ops.write((base + "/pin.2/room").c_str(), "Kitchen", 7, 0, nullptr);
	fs_ops.write((base + "/pin.2/name").c_str(), "Ceiling", 7, 0, nullptr);
	fs_ops.write((base + "/pin.3/role").c_str(), "light", 5, 0, nullptr);
	fs_ops.write((base + "/pin.4/role").c_str(), "socket", 6, 0, nullptr);
	fs_ops.write((base + "/pin.5/role").c_str(), "contact", 7, 0, nullptr);

	fs_ops.readdir("/", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("role"));
	seen.clear();
	res = fs_ops.getattr("/role", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	fs_ops.readdir("/role", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("light"));
	EXPECT_TRUE(has("motion"));
	EXPECT_FALSE(has("none"));
	seen.clear();
	EXPECT_EQ(fs_ops.getattr("/role/lamp", &st, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.getattr("/role/none", &st, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.getattr("/role/LIGHT", &st, nullptr), -ENOENT);
	res = fs_ops.getattr("/role/light/", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));

	fs_ops.readdir("/role/light", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("all"));
	EXPECT_TRUE(has("list"));
	EXPECT_TRUE(has((rom + ".2").c_str()));
	EXPECT_TRUE(has((rom + ".3").c_str()));
	EXPECT_FALSE(has((rom + ".4").c_str()));
	seen.clear();
	res = fs_ops.getattr(("/role/light/" + rom + ".2").c_str(), &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(fs_ops.getattr(("/role/light/" + rom + ".4").c_str(), &st, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.open(("/role/light/" + rom + ".2").c_str(), nullptr), 0);

	memset(buf, 0, sizeof(buf));
	res = fs_ops.read("/role/light/all", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 1);
	EXPECT_STREQ(buf, "0");

	// master switch: both lights, not the socket
	res = fs_ops.write("/role/light/all", "1\n", 2, 0, nullptr);
	EXPECT_EQ(res, 2);
	EXPECT_TRUE(dev->pin_is_on(2));
	EXPECT_TRUE(dev->pin_is_on(3));
	EXPECT_FALSE(dev->pin_is_on(4));
	memset(buf, 0, sizeof(buf));
	fs_ops.read("/role/light/all", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "2");

	std::string line2 = rom + ".2\ton\tkitchen\tCeiling\n";
	std::string line3 = rom + ".3\ton\t\tPIO.3\n";
	memset(buf, 0, sizeof(buf));
	res = fs_ops.read("/role/light/list", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, res), line2 + line3);
	res = fs_ops.getattr("/role/light/list", &st, nullptr);
	EXPECT_EQ(st.st_size, (off_t)(line2 + line3).size());
	// read in pieces, as a long list would be
	memset(buf, 0, sizeof(buf));
	res = fs_ops.read("/role/light/list", buf, sizeof(buf), line2.size(), nullptr);
	EXPECT_EQ(std::string(buf, res), line3);
	res = fs_ops.read("/role/light/list", buf, sizeof(buf), (line2 + line3).size(), nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_EQ(fs_ops.write("/role/light/list", "1", 1, 0, nullptr), -EPERM);

	res = fs_ops.write("/role/light/all", "0", 1, 0, nullptr);
	EXPECT_EQ(res, 1);
	EXPECT_FALSE(dev->pin_is_on(2));
	EXPECT_FALSE(dev->pin_is_on(3));
	EXPECT_EQ(fs_ops.write("/role/light/all", "2", 1, 0, nullptr), -EINVAL);
	EXPECT_EQ(fs_ops.write("/role/light/all", "on", 2, 0, nullptr), -EINVAL);

	// one pin
	res = fs_ops.write(("/role/light/" + rom + ".3").c_str(), "1", 1, 0, nullptr);
	EXPECT_EQ(res, 1);
	EXPECT_TRUE(dev->pin_is_on(3));
	EXPECT_FALSE(dev->pin_is_on(2));
	memset(buf, 0, sizeof(buf));
	fs_ops.read(("/role/light/" + rom + ".3").c_str(), buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "1");
	// an input is listed but not switched
	fs_ops.readdir("/role/contact", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has((rom + ".5").c_str()));
	seen.clear();
	EXPECT_EQ(fs_ops.write(("/role/contact/" + rom + ".5").c_str(), "1", 1, 0, nullptr), -EPERM);
	EXPECT_EQ(fs_ops.write("/role/contact/all", "1", 1, 0, nullptr), 1);
	EXPECT_EQ(fs_ops.write("/role/light", "1", 1, 0, nullptr), -EISDIR);

	for (int i = 2; i <= 5; i++) {
		std::string pin = base + "/pin." + std::to_string(i);
		fs_ops.write((pin + "/role").c_str(), "", 0, 0, nullptr);
		fs_ops.write((pin + "/room").c_str(), "", 0, 0, nullptr);
		fs_ops.write((pin + "/name").c_str(), "", 0, 0, nullptr);
	}
}

// /rooms lists the pins by room and holds a dark flag per room
TEST_F(FsTest, RoomDirs) {
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	auto has = [&](const char* n) {
		return std::find(seen.begin(), seen.end(), n) != seen.end();
	};
	auto rd = [&](const char* path) {
		char b[256] = {};
		int n = fs_ops.read(path, b, sizeof(b), 0, nullptr);
		return n < 0 ? std::to_string(n) : std::string(b, n);
	};
	const std::string rom = "29.0701F8FE6677F4";
	const std::string base = "/" + rom;
	struct stat st;

	ow.update_device(1, rom);
	ow.update_data();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	dev->cfg[CFG_PIN_ID + 2] = CFG_OUT_LOW;
	dev->cfg[CFG_PIN_ID + 5] = CFG_PASS;
	dev->data[PIO_OUT] = 0xff;
	// a room without a role counts as well
	fs_ops.write((base + "/pin.2/role").c_str(), "light", 5, 0, nullptr);
	fs_ops.write((base + "/pin.2/room").c_str(), "Kitchen", 7, 0, nullptr);
	fs_ops.write((base + "/pin.2/name").c_str(), "Ceiling", 7, 0, nullptr);
	fs_ops.write((base + "/pin.5/room").c_str(), "kitchen", 7, 0, nullptr);
	fs_ops.write((base + "/pin.6/room").c_str(), "hall", 4, 0, nullptr);

	fs_ops.readdir("/", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("rooms"));
	seen.clear();
	EXPECT_EQ(fs_ops.getattr("/rooms", &st, nullptr), 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	fs_ops.readdir("/rooms", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("kitchen"));
	EXPECT_TRUE(has("hall"));
	EXPECT_FALSE(has("Kitchen"));
	EXPECT_FALSE(has("garden"));
	seen.clear();
	// matched case-insensitively; any room name can be looked up
	EXPECT_EQ(fs_ops.getattr("/rooms/Kitchen", &st, nullptr), 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	EXPECT_EQ(fs_ops.getattr("/rooms/garden", &st, nullptr), 0);
	EXPECT_EQ(fs_ops.getattr("/rooms/living room", &st, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.getattr("/rooms/kitchen/brightness", &st, nullptr), -ENOENT);
	fs_ops.readdir("/rooms/kitchen", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("dark"));
	EXPECT_TRUE(has("list"));
	seen.clear();

	std::string list = rom + ".2\tlight\toff\tCeiling\n" + rom + ".5\tnone\t";
	EXPECT_EQ(rd("/rooms/Kitchen/list").substr(0, list.size()), list);
	EXPECT_EQ(rd("/rooms/hall/list").substr(0, rom.size() + 2), rom + ".6");
	EXPECT_EQ(rd("/rooms/garden/list"), "");
	EXPECT_EQ(fs_ops.getattr("/rooms/garden/list", &st, nullptr), 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(fs_ops.write("/rooms/kitchen/list", "1", 1, 0, nullptr), -EPERM);
	EXPECT_EQ(fs_ops.write("/rooms/kitchen", "1", 1, 0, nullptr), -EISDIR);

	// the dark flag follows the astro flag until the room has its own
	swHdl.dark_set(true);
	EXPECT_EQ(rd("/rooms/kitchen/dark"), "1\n");
	EXPECT_EQ(fs_ops.write("/rooms/Kitchen/dark", "0\n", 2, 0, nullptr), 2);
	EXPECT_EQ(rd("/rooms/kitchen/dark"), "0\n");
	EXPECT_FALSE(swHdl.is_dark("kitchen"));
	EXPECT_TRUE(swHdl.is_dark("hall"));
	EXPECT_TRUE(swHdl.is_dark());
	swHdl.dark_set(false);
	EXPECT_EQ(fs_ops.write("/rooms/kitchen/dark", "1", 1, 0, nullptr), 1);
	EXPECT_EQ(rd("/rooms/kitchen/dark"), "1\n");
	EXPECT_EQ(rd("/rooms/hall/dark"), "0\n");
	EXPECT_EQ(fs_ops.write("/rooms/kitchen/dark", "2", 1, 0, nullptr), -EINVAL);
	EXPECT_EQ(fs_ops.write("/rooms/kitchen/dark", "night", 5, 0, nullptr), -EINVAL);
	// a flag for a room no pin is in yet makes it listed
	EXPECT_EQ(fs_ops.write("/rooms/Garden/dark", "1", 1, 0, nullptr), 1);
	fs_ops.readdir("/rooms", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("garden"));
	seen.clear();
	// back to the astro flag: "auto" or an empty write
	EXPECT_EQ(fs_ops.write("/rooms/kitchen/dark", "auto\n", 5, 0, nullptr), 5);
	EXPECT_EQ(rd("/rooms/kitchen/dark"), "0\n");
	EXPECT_EQ(fs_ops.write("/rooms/garden/dark", "\n", 1, 0, nullptr), 1);
	EXPECT_FALSE(swHdl.has_dark("garden"));
	fs_ops.readdir("/rooms", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_FALSE(has("garden"));
	seen.clear();
	swHdl.dark_set(true);

	for (int i : { 2, 5, 6 }) {
		std::string pin = base + "/pin." + std::to_string(i);
		fs_ops.write((pin + "/role").c_str(), "", 0, 0, nullptr);
		fs_ops.write((pin + "/room").c_str(), "", 0, 0, nullptr);
		fs_ops.write((pin + "/name").c_str(), "", 0, 0, nullptr);
	}
}

// defined in src/ow_devices.cpp, what load() uses per device
extern std::unique_ptr<OwDev> make_device_from_json(const json& j);

// "poll" is common to every device type and has to survive a save and
// reload, whatever the type adds to or overrides in to_json()
TEST_F(FsTest, PollIsStoredForEveryDeviceType) {
	const struct {
		int bus;
		const char* rom;
	} devs[] = {
		{ 1, "29.0701F8FE6677F4" },	// ds2408
		{ 1, "28.0501FAFE6677A0" },	// ds1820
		{ 0, "20.0200F8FE66771E" },	// ds2450
		{ 1, "AD.0900F8FF6677E2" },	// ard_i2c
	};
	char buf[16];
	int res;

	for (const auto& d : devs) {
		ow.update_device(d.bus, d.rom);
		ow.update_data();
		std::string path = std::string("/") + d.rom + "/poll";

		res = fs_ops.write(path.c_str(), "7\n", 2, 0, nullptr);
		EXPECT_EQ(res, 2) << d.rom;
		res = fs_ops.read(path.c_str(), buf, sizeof(buf), 0, nullptr);
		EXPECT_GT(res, 0) << d.rom;
		EXPECT_STREQ(buf, "7") << d.rom;

		OwDev* dev = ow.find(d.rom);
		ASSERT_NE(dev, nullptr) << d.rom;
		json j = dev->to_json();
		EXPECT_EQ(j.value("poll", -1), 7) << d.rom << " " << j.dump();

		auto restored = make_device_from_json(j);
		ASSERT_NE(restored, nullptr) << d.rom;
		EXPECT_EQ(restored->to_json().value("poll", -1), 7) << d.rom;

		fs_ops.write(path.c_str(), "0\n", 2, 0, nullptr);
	}
}

TEST_F(FsTest, Ds2408Level) {
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	char buf[16];
	int res;

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// level_set() goes over the (simulated) bus, which needs dev->ds
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	for (int i = 0; i < 8; i++)
		dev->cfg[CFG_PIN_ID + i] = CFG_OUT_LOW;
	dev->cfg[CFG_PIN_ID + 3] = CFG_OUT_PWM;

	// listed only for the PWM pin
	fs_ops.readdir("/29.0701F8FE6677F4", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_NE(std::find(seen.begin(), seen.end(), "level.3"), seen.end());
	for (int i : { 0, 1, 2, 4, 5, 6, 7 })
		EXPECT_EQ(std::find(seen.begin(), seen.end(), "level." + std::to_string(i)), seen.end()) << i;

	struct stat st;
	EXPECT_EQ(fs_ops.getattr("/29.0701F8FE6677F4/level.3", &st, nullptr), 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));

	// starts at 0, takes 0..100
	res = fs_ops.read("/29.0701F8FE6677F4/level.3", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 1);
	EXPECT_STREQ(buf, "0");
	for (const char* v : { "100", "50", "1", "0" }) {
		std::string in = std::string(v) + "\n";
		res = fs_ops.write("/29.0701F8FE6677F4/level.3", in.c_str(), in.size(), 0, nullptr);
		EXPECT_EQ(res, (int)in.size()) << v;
		res = fs_ops.read("/29.0701F8FE6677F4/level.3", buf, sizeof(buf), 0, nullptr);
		EXPECT_STREQ(buf, v);
	}

	// out of range or not a number: rejected, value unchanged
	fs_ops.write("/29.0701F8FE6677F4/level.3", "42", 2, 0, nullptr);
	for (const char* v : { "101", "-1", "abc", "" }) {
		res = fs_ops.write("/29.0701F8FE6677F4/level.3", v, strlen(v), 0, nullptr);
		EXPECT_EQ(res, -EINVAL) << "'" << v << "'";
	}
	fs_ops.read("/29.0701F8FE6677F4/level.3", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "42");

	// the switch handler goes through pin_switch(), not level.*: the
	// level it applies has to be what level.N and PIO.N read back
	auto level3 = [&]() {
		fs_ops.read("/29.0701F8FE6677F4/level.3", buf, sizeof(buf), 0, nullptr);
		std::string l(buf);
		fs_ops.read("/29.0701F8FE6677F4/PIO.3", buf, sizeof(buf), 0, nullptr);
		EXPECT_EQ(l, std::string(buf)) << "level.3 and PIO.3 disagree";
		return l;
	};
	EXPECT_EQ(dev->pin_switch(3, OFF), 0);
	EXPECT_EQ(level3(), "0");
	EXPECT_EQ(dev->pin_switch(3, ON), 0);	// no level given: full on
	EXPECT_EQ(level3(), "100");
	EXPECT_EQ(dev->pin_switch(3, TOGGLE), 0);
	EXPECT_EQ(level3(), "0");
	EXPECT_EQ(dev->pin_switch(3, TOGGLE), 0);
	EXPECT_EQ(level3(), "100");
	EXPECT_EQ(dev->pin_switch(3, ON, 30), 0);
	EXPECT_EQ(level3(), "30");
	// and PIO.N on a PWM pin is the same level
	fs_ops.write("/29.0701F8FE6677F4/PIO.3", "70", 2, 0, nullptr);
	EXPECT_EQ(level3(), "70");

	// not a PWM pin: neither readable nor writable
	EXPECT_EQ(fs_ops.read("/29.0701F8FE6677F4/level.2", buf, sizeof(buf), 0, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.write("/29.0701F8FE6677F4/level.2", "50", 2, 0, nullptr), -ENOENT);
}

TEST_F(FsTest, Ds2408AlarmLatches) {
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	auto in_alarm = [&](const std::string& rom) {
		seen.clear();
		fs_ops.readdir("/alarm", &seen, record, 0, nullptr, FUSE_READDIR_PLUS);
		return std::find(seen.begin(), seen.end(), rom) != seen.end();
	};
	auto latched = [&](int i) {
		char buf[8];
		std::string path = "/29.0701F8FE6677F4/latch." + std::to_string(i);
		fs_ops.read(path.c_str(), buf, sizeof(buf), 0, nullptr);
		return std::string(buf);
	};
	uint8_t adr[8] = { 0x29, 0x07, 0x01, 0xF8, 0xFE, 0x66, 0x77, 0xF4 };

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// the alarm read goes over the (simulated) bus, which needs dev->ds,
	// and dev_alarm() logs to the switch handler's bus
	ow.begin();
	swHdl.begin(&ds);
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	fs_ops.write("/29.0701F8FE6677F4/latch.0", "0", 1, 0, nullptr);
	EXPECT_FALSE(in_alarm(dev->rom));

	// an alarm: what the register read leaves in data[PIO_LATCH] is kept
	// (the simulated bus reads nothing, so preset it)
	dev->data[STAT] = 0;
	dev->data[PIO_LATCH] = 0x05;
	swHdl.dev_alarm(1, adr);
	EXPECT_TRUE(dev->alarm);
	EXPECT_TRUE(in_alarm(dev->rom));
	// the read reset the latch on the device, data[] mirrors that; the
	// latches stay available through latch.* only
	EXPECT_EQ(dev->data[PIO_LATCH], 0);
	EXPECT_EQ(latched(0), "1");
	EXPECT_EQ(latched(1), "0");
	EXPECT_EQ(latched(2), "1");

	// any other register read (e.g. an uncached BYTE) does not touch it
	dev->data[PIO_LATCH] = 0;
	EXPECT_EQ(latched(0), "1");
	// a second alarm before clearing adds to it
	dev->data[PIO_LATCH] = 0x02;
	swHdl.dev_alarm(1, adr);
	EXPECT_EQ(latched(0), "1");
	EXPECT_EQ(latched(1), "1");
	// an invalid latch read (0xff) is not taken over
	dev->data[PIO_LATCH] = 0xff;
	swHdl.dev_alarm(1, adr);
	EXPECT_EQ(latched(3), "0");

	// below /alarm the device is the same as in the root: a directory
	// with its own entries (not the alarm list again), readable files
	std::string adir = "/alarm/" + dev->rom;
	struct stat st;
	EXPECT_EQ(fs_ops.getattr(adir.c_str(), &st, nullptr), 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	seen.clear();
	EXPECT_EQ(fs_ops.readdir(adir.c_str(), &seen, record, 0, nullptr, FUSE_READDIR_PLUS), 0);
	EXPECT_NE(std::find(seen.begin(), seen.end(), "BYTE"), seen.end());
	EXPECT_EQ(std::find(seen.begin(), seen.end(), dev->rom), seen.end());
	for (const auto& name : seen) {
		std::string p = adir + "/" + name;
		EXPECT_EQ(fs_ops.getattr(p.c_str(), &st, nullptr), 0) << p;
	}
	std::string alatch = adir + "/latch.0";
	char buf[8];
	EXPECT_EQ(fs_ops.open(alatch.c_str(), nullptr), 0);
	EXPECT_EQ(fs_ops.read(alatch.c_str(), buf, sizeof(buf), 0, nullptr), 1);
	EXPECT_STREQ(buf, "1");
	// "/alarm/" itself is still the alarm list
	seen.clear();
	fs_ops.readdir("/alarm/", &seen, record, 0, nullptr, FUSE_READDIR_PLUS);
	EXPECT_NE(std::find(seen.begin(), seen.end(), dev->rom), seen.end());

	// 0 to any latch, here through the /alarm path, clears all of them
	// and the alarm
	std::string alatch5 = adir + "/latch.5";
	EXPECT_EQ(fs_ops.write(alatch5.c_str(), "0\n", 2, 0, nullptr), 2);
	EXPECT_FALSE(dev->alarm);
	EXPECT_FALSE(in_alarm(dev->rom));
	for (int i = 0; i < 8; i++)
		EXPECT_EQ(latched(i), "0") << i;
}

// owfs compatible aggregates: PIO.ALL/BYTE, sensed.ALL/BYTE, latch.ALL/BYTE
TEST_F(FsTest, Ds2408Aggregates) {
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	auto rd = [](const char* file) {
		char buf[32] = {};
		std::string path = std::string("/29.0701F8FE6677F4/") + file;
		int res = fs_ops.read(path.c_str(), buf, sizeof(buf), 0, nullptr);
		return res < 0 ? std::to_string(res) : std::string(buf, res);
	};
	auto wr = [](const char* file, const char* v) {
		std::string path = std::string("/29.0701F8FE6677F4/") + file;
		return fs_ops.write(path.c_str(), v, strlen(v), 0, nullptr);
	};
	uint8_t adr[8] = { 0x29, 0x07, 0x01, 0xF8, 0xFE, 0x66, 0x77, 0xF4 };

	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	// pio_set()/level_set() and the alarm read go over the (simulated)
	// bus, which needs dev->ds
	ow.begin();
	swHdl.begin(&ds);
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	for (int i = 0; i < 8; i++)
		dev->cfg[CFG_PIN_ID + i] = CFG_OUT_LOW;
	dev->cfg[CFG_PIN_ID + 3] = CFG_OUT_PWM;

	// always listed, like in owfs
	fs_ops.readdir("/29.0701F8FE6677F4", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	for (const char* n : { "PIO.ALL", "PIO.BYTE", "sensed.ALL", "sensed.BYTE",
			"latch.ALL", "latch.BYTE" })
		EXPECT_NE(std::find(seen.begin(), seen.end(), n), seen.end()) << n;
	// room for eight comma separated values, and for 255
	struct stat st;
	EXPECT_EQ(fs_ops.getattr("/29.0701F8FE6677F4/PIO.ALL", &st, nullptr), 0);
	EXPECT_EQ(st.st_size, 8 * 3 + 7);
	EXPECT_EQ(fs_ops.getattr("/29.0701F8FE6677F4/latch.BYTE", &st, nullptr), 0);
	EXPECT_EQ(st.st_size, 3);

	// PIO: inverted output latch, bit 0 first
	dev->data[PIO_OUT] = 0xff & ~0x05;
	EXPECT_EQ(rd("PIO.ALL"), "1,0,1,0,0,0,0,0");
	EXPECT_EQ(rd("PIO.BYTE"), "5");
	// not caught by the plain BYTE (raw output latch)
	EXPECT_EQ(rd("BYTE"), std::to_string(0xff & ~0x05));

	// writing: plain outputs in the latch, the PWM pin by its level
	EXPECT_EQ(wr("PIO.ALL", "0,1,0,1,0,0,0,1\n"), 16);
	EXPECT_EQ(dev->data[PIO_OUT] & 0xf7, 0xff & ~0x82 & 0xf7);
	EXPECT_EQ(rd("level.3"), "100");
	EXPECT_EQ(rd("PIO.BYTE"), std::to_string(0x8a));
	EXPECT_EQ(wr("PIO.BYTE", "1"), 1);
	EXPECT_EQ(rd("PIO.ALL"), "1,0,0,0,0,0,0,0");
	EXPECT_EQ(rd("level.3"), "0");
	for (const char* v : { "", "1,0", "1,0,0,0,0,0,0,0,0", "2,0,0,0,0,0,0,0", "x" })
		EXPECT_EQ(wr("PIO.ALL", v), -EINVAL) << v;
	for (const char* v : { "", "256", "-1", "1x" })
		EXPECT_EQ(wr("PIO.BYTE", v), -EINVAL) << v;
	EXPECT_EQ(rd("PIO.BYTE"), "1");

	// sensed: the logic state as is, read only (a write is ignored, as
	// for sensed.N)
	dev->data[PIO_LS] = 0x81;
	EXPECT_EQ(rd("sensed.ALL"), "1,0,0,0,0,0,0,1");
	EXPECT_EQ(rd("sensed.BYTE"), "129");
	wr("sensed.ALL", "0,0,0,0,0,0,0,0");
	wr("sensed.BYTE", "0");
	EXPECT_EQ(dev->data[PIO_LS], 0x81);
	EXPECT_EQ(rd("sensed.BYTE"), "129");

	// latch: the latches collected by the alarm handling
	dev->data[STAT] = 0;
	dev->data[PIO_LATCH] = 0x06;
	swHdl.dev_alarm(1, adr);
	EXPECT_TRUE(dev->alarm);
	EXPECT_EQ(rd("latch.ALL"), "0,1,1,0,0,0,0,0");
	EXPECT_EQ(rd("latch.BYTE"), "6");
	// any value written to any of them clears all, as in owfs
	EXPECT_EQ(wr("latch.ALL", "x"), 1);
	EXPECT_FALSE(dev->alarm);
	EXPECT_EQ(rd("latch.BYTE"), "0");
	dev->data[PIO_LATCH] = 0x01;
	swHdl.dev_alarm(1, adr);
	EXPECT_EQ(rd("latch.0"), "1");
	EXPECT_EQ(wr("latch.BYTE", "1"), 1);
	EXPECT_EQ(rd("latch.0"), "0");
	dev->data[PIO_LATCH] = 0x01;
	swHdl.dev_alarm(1, adr);
	EXPECT_EQ(wr("latch.4", "1"), 1);
	EXPECT_FALSE(dev->alarm);
	EXPECT_EQ(rd("latch.ALL"), "0,0,0,0,0,0,0,0");
}

// A device change raised while the device is locked reaches the plugins
// only once the (outermost) lock is released, see OwDev::notify_change()
TEST_F(FsTest, DeviceChangeSentAfterUnlock) {
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	ow.begin();
	ds2408* dev = (ds2408*)ow.find(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);
	dev->data[PIO_OUT] = 0xff;

	plugins.remove("faulty");
	plugins.load(json{ { "faulty", { { "mode", "record" } } } });
	{
		auto outer = dev->lock();
		{
			auto inner = dev->lock();
			EXPECT_EQ(dev->pio_set(0x0f), 0xAA);
		}
		// inner released, outer still held: nothing sent yet
		EXPECT_EQ(plugins.config_of("faulty")["changes"], 0);
	}
	json cfg = plugins.config_of("faulty");
	EXPECT_EQ(cfg["changes"], 1);
	EXPECT_EQ(cfg["last"]["pio"], 0x0f);

	// without an outer lock it goes out straight away
	EXPECT_EQ(dev->pio_set(0xf0), 0xAA);
	EXPECT_EQ(plugins.config_of("faulty")["changes"], 2);
	plugins.remove("faulty");
}

// the window file of a sensor and of its room
TEST_F(FsTest, Ds1820WindowRoom) {
	char buf[16];
	ow.update_device(1, "28.0501FAFE6677A0");
	ow.update_data();
	ds1820* dev = (ds1820*)ow.find(1, 5, 0x28);
	ASSERT_NE(dev, nullptr);
	dev->room = "attic";
	int n = fs_ops.read("/28.0501FAFE6677A0/window", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, n > 0 ? n : 0), "0");
	n = fs_ops.read("/rooms/attic/window", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, n > 0 ? n : 0), "0\n");
	auto rooms = ow.rooms();
	EXPECT_NE(std::find(rooms.begin(), rooms.end(), "attic"), rooms.end());

	dev->win_open = true;
	n = fs_ops.read("/28.0501FAFE6677A0/window", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, n > 0 ? n : 0), "1");
	n = fs_ops.read("/rooms/attic/window", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, n > 0 ? n : 0), "1\n");
	EXPECT_EQ(fs_ops.write("/rooms/attic/window", "0", 1, 0, nullptr), -EPERM);
	auto temps = ow.temps();
	auto it = std::find_if(temps.begin(), temps.end(), [](const TempInfo& t) { return t.rom == "28.0501FAFE6677A0"; });
	ASSERT_NE(it, temps.end());
	EXPECT_TRUE(it->window);
	dev->win_open = false;
	dev->room = "";
}

TEST_F(FsTest, Ds1820Cfg) {
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	char buf[128];
	int res;
	struct stat st;
	// all of what reading cfg prints: DS1820_CFG_SIZE times "XX "
	auto cfg_str = [&]() {
		buf[0] = '\0';
		fs_ops.read("/28.0501FAFE6677A0/cfg", buf, sizeof(buf), 0, nullptr);
		return std::string(buf);
	};
	static_assert(DS1820_CFG_SIZE == 8, "the expected strings below are 8 bytes");

	ow.update_device(1, "28.0501FAFE6677A0");
	ow.update_data();
	// cfg_read()/cfg_write() go over the (simulated) bus, needs dev->ds
	ow.begin();
	ds1820* dev = (ds1820*)ow.find(1, 5, 0x28);
	ASSERT_NE(dev, nullptr);

	// listed, a regular file
	fs_ops.readdir("/28.0501FAFE6677A0", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_NE(std::find(seen.begin(), seen.end(), "cfg"), seen.end());
	EXPECT_EQ(fs_ops.getattr("/28.0501FAFE6677A0/cfg", &st, nullptr), 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(st.st_size, 3 * DS1820_CFG_SIZE);

	// starts out all 0, one "XX " per byte
	res = fs_ops.read("/28.0501FAFE6677A0/cfg", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 3 * DS1820_CFG_SIZE);
	EXPECT_EQ(cfg_str(), "00 00 00 00 00 00 00 00 ");

	// hex bytes, any white space, upper or lower case, one or two digits
	const char* in = "a5 1 \n21  FF\n";
	res = fs_ops.write("/28.0501FAFE6677A0/cfg", in, strlen(in), 0, nullptr);
	EXPECT_EQ(res, (int)strlen(in));
	// the rest is left alone
	EXPECT_EQ(cfg_str(), "A5 01 21 FF 00 00 00 00 ");

	// what reading prints can be written back unchanged
	fs_ops.read("/28.0501FAFE6677A0/cfg", buf, sizeof(buf), 0, nullptr);
	std::string all(buf);
	res = fs_ops.write("/28.0501FAFE6677A0/cfg", all.c_str(), all.size(), 0, nullptr);
	EXPECT_EQ(res, (int)all.size());
	EXPECT_EQ(cfg_str(), "A5 01 21 FF 00 00 00 00 ");

	// rejected, and the cached cfg stays as it was
	const char* bad[] = { "", "  \n", "0x10", "100", "1g", "-1", "10,20" };
	for (const char* b : bad) {
		res = fs_ops.write("/28.0501FAFE6677A0/cfg", b, strlen(b), 0, nullptr);
		EXPECT_EQ(res, -EINVAL) << "input '" << b << "'";
	}
	// exactly DS1820_CFG_SIZE bytes are taken
	const char* full = "1 2 3 4 5 6 7 8";
	res = fs_ops.write("/28.0501FAFE6677A0/cfg", full, strlen(full), 0, nullptr);
	EXPECT_EQ(res, (int)strlen(full));
	EXPECT_EQ(cfg_str(), "01 02 03 04 05 06 07 08 ");
	fs_ops.write("/28.0501FAFE6677A0/cfg", "a5 1 21 ff 0 0 0 0", 18, 0, nullptr);
	std::string too_many;
	for (int i = 0; i <= DS1820_CFG_SIZE; i++)
		too_many += "01 ";
	res = fs_ops.write("/28.0501FAFE6677A0/cfg", too_many.c_str(), too_many.size(), 0, nullptr);
	EXPECT_EQ(res, -EINVAL);
	EXPECT_EQ(cfg_str(), "A5 01 21 FF 00 00 00 00 ");

	// the uncached read goes through cfg_read() (the simulated bus reads
	// nothing, so the cache is unchanged)
	res = fs_ops.read("/uncached/28.0501FAFE6677A0/cfg", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 3 * DS1820_CFG_SIZE);
	EXPECT_EQ(cfg_str(), "A5 01 21 FF 00 00 00 00 ");

	// directly: cfg_read() reports the size, cfg_write() takes over what
	// it wrote into the cache, longer input is cut to DS1820_CFG_SIZE
	EXPECT_EQ(dev->cfg_read(), DS1820_CFG_SIZE);
	uint8_t data[DS1820_CFG_SIZE + 4] = { 0x11, 0x22, 0x33 };
	EXPECT_EQ(dev->cfg_write(data, 3), 3);
	EXPECT_EQ(cfg_str(), "11 22 33 FF 00 00 00 00 ");
	EXPECT_EQ(dev->cfg_write(data, DS1820_CFG_SIZE + 4), DS1820_CFG_SIZE);
	EXPECT_EQ(cfg_str(), "11 22 33 00 00 00 00 00 ");

	// leave it zeroed for other tests
	std::memset(data, 0, sizeof(data));
	dev->cfg_write(data, DS1820_CFG_SIZE);
}

// get_name()/get_type() hand out copies: a rename from another thread
// cannot invalidate what a plugin already got
TEST_F(FsTest, DevNameAndTypeAreCopies) {
	ow.update_device(1, "29.0701F8FE6677F4");
	ow.update_data();
	IDev* dev = ow.get_dev(0x290701F8FE6677F4);
	ASSERT_NE(dev, nullptr);

	fs_ops.write("/29.0701F8FE6677F4/name", "kitchen\n", 8, 0, nullptr);
	std::string before = dev->get_name();
	EXPECT_EQ(before, "kitchen");
	EXPECT_EQ(dev->get_type(), "ds2408");

	fs_ops.write("/29.0701F8FE6677F4/name", "a much longer hallway name\n", 27, 0, nullptr);
	EXPECT_EQ(before, "kitchen");
	EXPECT_EQ(dev->get_name(), "a much longer hallway name");
	fs_ops.write("/29.0701F8FE6677F4/name", "\n", 1, 0, nullptr);
}

TEST_F(FsTest, SaveConfig) {
	namespace fsys = std::filesystem;
	char buf[1024];
	int res;
	std::string old_path = ow.get_data_path();
	int old_interval = ow.get_save_interval();
	fsys::path file = fsys::temp_directory_path() / "in10dfs_save_test.json";
	fsys::path tmp = file.string() + ".tmp";
	fsys::remove(file);
	fsys::remove_all(tmp);
	ow.set_data_path(file.string());
	auto saved_ok = [&]() {
		std::ifstream in(file);
		if (!in)
			return false;
		json j = json::parse(in, nullptr, false);
		return !j.is_discarded() && j.contains("devices") && j.contains("save_interval");
	};

	// settings/save: now, a complete file, no temporary one left
	EXPECT_EQ(fs_ops.open("/settings/save", nullptr), 0);
	res = fs_ops.write("/settings/save", "1\n", 2, 0, nullptr);
	EXPECT_EQ(res, 2);
	EXPECT_TRUE(saved_ok());
	EXPECT_FALSE(fsys::exists(tmp));
	fs_ops.read("/status/health", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf).find("last_save -"), std::string::npos) << buf;
	EXPECT_NE(std::string(buf).find("\nlast_save 20"), std::string::npos) << buf;

	// settings/save_interval: seconds, up to a day, stored in the config
	res = fs_ops.write("/settings/save_interval", "3600\n", 5, 0, nullptr);
	EXPECT_EQ(res, 5);
	res = fs_ops.read("/settings/save_interval", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "3600");
	EXPECT_EQ(fs_ops.write("/settings/save_interval", "86400", 5, 0, nullptr), 5);
	for (const char* bad : { "86401", "-1", "abc", "", "10s" })
		EXPECT_EQ(fs_ops.write("/settings/save_interval", bad, strlen(bad), 0, nullptr), -EINVAL) << bad;
	EXPECT_EQ(ow.get_save_interval(), 86400);
	ow.save();
	{
		std::ifstream in(file);
		EXPECT_EQ(json::parse(in)["save_interval"], 86400);
	}

	// the timer: due after the interval, not before; 0 is off
	ow.set_save_interval(10);
	auto t0 = HrClock::now();
	ow.save_poll(t0);
	fsys::remove(file);
	EXPECT_EQ(ow.save_poll(t0 + std::chrono::seconds(5)), 0);
	EXPECT_FALSE(fsys::exists(file));
	EXPECT_EQ(ow.save_poll(t0 + std::chrono::seconds(10)), 1);
	EXPECT_TRUE(saved_ok());
	ow.set_save_interval(0);
	fsys::remove(file);
	EXPECT_EQ(ow.save_poll(t0 + std::chrono::hours(48)), 0);
	EXPECT_FALSE(fsys::exists(file));

	// a failing save leaves the old file as it was
	{
		std::ofstream(file) << "old";
	}
	fsys::create_directory(tmp);	// the temporary file cannot be written
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	res = fs_ops.write("/settings/save", "1", 1, 0, nullptr);
	logger.set_level(lvl);
	EXPECT_LT(res, 0);
	{
		std::ifstream in(file);
		std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		EXPECT_EQ(content, "old");
	}
	fsys::remove_all(tmp);
	fsys::remove(file);

	ow.set_data_path(old_path);
	ow.set_save_interval(old_interval);
}

// a plugin that is never loaded from a library, only to own files
class FilesPlugin : public Plugin {
public:
	void init(ILogger*, IDevices*) override {}
	void exit() override {}
	void info() override {}
	int action(const ActionEvent&) override { return 0; }
	json config_get() const override { return json::object(); }
	void config_set(const json&) override {}
	int fs_read(const string& path, char* buf, size_t size) override
	{
		return std::snprintf(buf, size, "%s", path.c_str());
	}
};

// Plugins add files of their own: in directories of the daemon's, never
// over its files, gone with the plugin
TEST_F(FsTest, PluginFiles)
{
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	auto has = [&](const char* n) {
		return std::find(seen.begin(), seen.end(), n) != seen.end();
	};
	char buf[128] = {};
	struct stat st;
	int res;

	// the example plugin adds status/example and example/echo
	plugins.load(json{ { "example", json::object() } });
	res = fs_ops.getattr("/status/example", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISREG(st.st_mode));
	EXPECT_EQ(st.st_size, 32);
	res = fs_ops.getattr("/example", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	fs_ops.readdir("/", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("example"));
	EXPECT_TRUE(has("status"));
	// once each, the root lists "status" itself as well
	EXPECT_EQ(std::count(seen.begin(), seen.end(), "status"), 1);
	seen.clear();
	fs_ops.readdir("/status", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("example"));
	EXPECT_TRUE(has("health"));
	seen.clear();
	fs_ops.readdir("/example", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("echo"));
	EXPECT_TRUE(has("."));
	seen.clear();

	EXPECT_EQ(fs_ops.open("/status/example", nullptr), 0);
	res = fs_ops.read("/status/example", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(std::string(buf, res > 0 ? res : 0), "example plugin running\n");
	// all of it comes with the first read
	EXPECT_EQ(fs_ops.read("/status/example", buf, sizeof(buf), res, nullptr), 0);
	EXPECT_EQ(fs_ops.write("/status/example", "x", 1, 0, nullptr), -EACCES);
	res = fs_ops.write("/example/echo", "hello", 5, 0, nullptr);
	EXPECT_EQ(res, 5);
	memset(buf, 0, sizeof(buf));
	res = fs_ops.read("/example/echo", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "hello");
	// the daemon's own files next to them are untouched
	EXPECT_GT(fs_ops.read("/status/health", buf, sizeof(buf), 0, nullptr), 0);

	FilesPlugin own;
	own.name = "own";
	// the daemon's: its files, the directories it fills itself
	const char* taken[] = {
		"status", "settings", "status/health", "status/health/x",
		"settings/plugins/x", "switches/x", "role/x", "alarm/x",
		"bus.1/x", "29.0701F8FE6677F4/x",
		// another plugin's file, or a file where a directory is
		"status/example", "status/example/x", "example",
		// not a path
		"", "/abs", "a//b", "a/../b", "a/",
	};
	for (const char* t : taken)
		EXPECT_FALSE(plugins.file_add(&own, t, 8)) << t;
	EXPECT_FALSE(plugins.file_add(&own, "status/own", 0));

	EXPECT_TRUE(plugins.file_add(&own, "status/own", 8));
	EXPECT_TRUE(plugins.file_add(&own, "settings/own", 8));
	EXPECT_TRUE(plugins.file_add(&own, "own/a/b", 8));
	// again: only the size changes
	EXPECT_TRUE(plugins.file_add(&own, "status/own", 20));
	fs_ops.getattr("/status/own", &st, nullptr);
	EXPECT_EQ(st.st_size, 20);
	res = fs_ops.getattr("/own/a", &st, nullptr);
	EXPECT_EQ(res, 0);
	EXPECT_TRUE(S_ISDIR(st.st_mode));
	memset(buf, 0, sizeof(buf));
	fs_ops.read("/own/a/b", buf, sizeof(buf), 0, nullptr);
	EXPECT_STREQ(buf, "own/a/b");
	fs_ops.readdir("/settings", &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	EXPECT_TRUE(has("own"));
	EXPECT_TRUE(has("plugins"));
	seen.clear();
	// Plugin::fs_write() refuses by default
	EXPECT_EQ(fs_ops.write("/status/own", "x", 1, 0, nullptr), -EACCES);
	// only the owner removes a file
	FilesPlugin other;
	other.name = "other";
	EXPECT_FALSE(plugins.file_remove(&other, "status/own"));
	EXPECT_TRUE(plugins.file_remove(&own, "status/own"));
	EXPECT_EQ(fs_ops.getattr("/status/own", &st, nullptr), -ENOENT);
	EXPECT_TRUE(plugins.file_remove(&own, "settings/own"));
	EXPECT_TRUE(plugins.file_remove(&own, "own/a/b"));
	EXPECT_EQ(fs_ops.getattr("/own", &st, nullptr), -ENOENT);

	// a plugin throwing from a read fails that read alone
	plugins.remove("faulty");
	plugins.load(json{ { "faulty", { { "mode", "fs_read" } } } });
	LogLevel lvl = logger.get_level();
	logger.set_level(LogLevel::NONE);
	EXPECT_EQ(fs_ops.read("/status/faulty", buf, sizeof(buf), 0, nullptr), -EIO);
	logger.set_level(lvl);
	plugins.remove("faulty");
	EXPECT_EQ(fs_ops.getattr("/status/faulty", &st, nullptr), -ENOENT);

	// unloaded: its files are gone
	plugins.remove("example");
	EXPECT_EQ(fs_ops.getattr("/status/example", &st, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.getattr("/example/echo", &st, nullptr), -ENOENT);
	EXPECT_EQ(fs_ops.read("/example/echo", buf, sizeof(buf), 0, nullptr), -ENOENT);
	plugins.load(json{ { "example", json::object() } });
}

static std::vector<std::string> dir_list(const char* dir)
{
	std::vector<std::string> seen;
	auto record = [](void* buf, const char* name, const struct stat*,
					 off_t, enum fuse_fill_dir_flags) {
		static_cast<std::vector<std::string>*>(buf)->push_back(name);
		return 0;
	};
	fs_ops.readdir(dir, &seen, record, 0, nullptr, (enum fuse_readdir_flags)0);
	return seen;
}

static bool dir_has(const char* dir, const std::string& name)
{
	auto seen = dir_list(dir);
	return std::find(seen.begin(), seen.end(), name) != seen.end();
}

/* status/stale: a device marked stale is not polled, but stays as it
   is otherwise; taken back by hand or by a search */
TEST_F(FsTest, StaleDevice) {
	const std::string rom = "29.0701F8FE6677F4";
	const std::string mark = rom + "\n";
	char buf[256];
	struct stat st;

	ow.update_device(1, rom);
	ow.update_data();
	ow.begin();
	auto* dev = dynamic_cast<ds2408*>(ow.find(rom));
	ASSERT_NE(dev, nullptr);
	plugins.remove("faulty");
	plugins.load(json{ { "faulty", { { "mode", "record" } } } });
	EXPECT_EQ(fs_ops.getattr("/status/stale", &st, nullptr), 0);

	EXPECT_EQ(fs_ops.write("/status/stale", mark.c_str(), mark.size(), 0, nullptr), (int)mark.size());
	EXPECT_TRUE(dev->stale);
	memset(buf, 0, sizeof(buf));
	EXPECT_EQ(fs_ops.read("/status/stale", buf, sizeof(buf), 0, nullptr), (int)mark.size());
	EXPECT_EQ(std::string(buf), mark);
	json cfg = plugins.config_of("faulty");
	EXPECT_EQ(cfg["changes"], 1);
	EXPECT_EQ(cfg["last"]["rom"], rom);
	EXPECT_EQ(cfg["last"]["state"], "stale");
	// marking again changes nothing
	EXPECT_EQ(fs_ops.write("/status/stale", mark.c_str(), mark.size(), 0, nullptr), (int)mark.size());
	EXPECT_EQ(plugins.config_of("faulty")["changes"], 1);

	// still listed and usable
	EXPECT_TRUE(dir_has("/", rom));
	EXPECT_EQ(fs_ops.getattr(("/" + rom + "/BYTE").c_str(), &st, nullptr), 0);
	EXPECT_EQ(fs_ops.open(("/bus.1/" + rom + "/BYTE").c_str(), nullptr), 0);

	// not polled: due, but left alone
	dev->poll_interval = 1;
	dev->last_poll = HrClock::now() - std::chrono::seconds(5);
	auto before = dev->last_poll;
	ow.dev_poll();
	EXPECT_EQ(dev->last_poll, before);

	// kept in the config, and loaded as such
	json j = dev->to_json();
	EXPECT_EQ(j.value("stale", false), true);
	ds2408 loaded;
	loaded.from_json(j);
	EXPECT_TRUE(loaded.stale);

	// taken back by hand, also without the CRC byte: polled again
	const std::string back = "-290701F8FE6677";
	EXPECT_EQ(fs_ops.write("/status/stale", back.c_str(), back.size(), 0, nullptr), (int)back.size());
	EXPECT_FALSE(dev->stale);
	EXPECT_EQ(plugins.config_of("faulty")["last"]["state"], "running");
	EXPECT_FALSE(dev->to_json().contains("stale"));
	ow.dev_poll();
	EXPECT_NE(dev->last_poll, before);
	dev->poll_interval = 0;
	// nothing stale left: an empty file
	EXPECT_EQ(fs_ops.read("/status/stale", buf, sizeof(buf), 0, nullptr), 0);

	// a search that finds it takes it back - the simulated bus has it
	EXPECT_EQ(fs_ops.write("/status/stale", mark.c_str(), mark.size(), 0, nullptr), (int)mark.size());
	EXPECT_TRUE(dir_has("/uncached", rom));
	EXPECT_FALSE(dev->stale);

	// bad input
	for (const char* bad : { "", "-", "abc", "29.07" })
		EXPECT_EQ(fs_ops.write("/status/stale", bad, strlen(bad), 0, nullptr), -EINVAL) << bad;
	EXPECT_EQ(fs_ops.write("/status/stale", "29.0101010101010101", 19, 0, nullptr), -ENOENT);

	plugins.remove("faulty");
}

/* settings/unplug: the device is dropped, also from the config; a
   search adds it again as a new one */
TEST_F(FsTest, UnplugDevice) {
	const std::string rom = "29.0701F8FE6677F4";
	const std::string unplug = rom + "\n";
	const std::string other = "29.0200FDFF6677F8";
	struct stat st;

	ow.update_device(1, rom);
	ow.update_device(0, other);
	ow.update_data();
	ow.begin();
	OwDev* dev = ow.find(rom);
	ASSERT_NE(dev, nullptr);
	fs_ops.write(("/" + rom + "/name").c_str(), "hallway", 7, 0, nullptr);
	plugins.remove("faulty");
	plugins.load(json{ { "faulty", { { "mode", "record" } } } });
	EXPECT_EQ(fs_ops.getattr("/settings/unplug", &st, nullptr), 0);

	EXPECT_EQ(fs_ops.write("/settings/unplug", unplug.c_str(), unplug.size(), 0, nullptr), (int)unplug.size());
	EXPECT_TRUE(dev->removed);
	EXPECT_EQ(ow.find(rom), nullptr);
	EXPECT_FALSE(dir_has("/", rom));
	EXPECT_FALSE(dir_has("/bus.1", rom));
	EXPECT_TRUE(dir_has("/", other));
	EXPECT_EQ(fs_ops.getattr(("/" + rom + "/BYTE").c_str(), &st, nullptr), -ENOENT);
	json cfg = plugins.config_of("faulty");
	EXPECT_EQ(cfg["last"]["rom"], rom);
	EXPECT_EQ(cfg["last"]["state"], "unplugged");
	// gone from the config
	{
		namespace fsys = std::filesystem;
		fsys::path file = fsys::temp_directory_path() / "in10dfs_unplug_test.json";
		ASSERT_EQ(ow.save(file.string()), 0);
		std::ifstream in(file);
		json j = json::parse(in);
		bool has_other = false;
		for (const auto& d : j["devices"]) {
			EXPECT_NE(d["rom"], rom);
			has_other |= d["rom"] == other;
		}
		EXPECT_TRUE(has_other);
		fsys::remove(file);
	}
	// a second time it is unknown
	EXPECT_EQ(fs_ops.write("/settings/unplug", unplug.c_str(), unplug.size(), 0, nullptr), -ENOENT);

	// found again by a search: a new device, without the old config
	EXPECT_TRUE(dir_has("/uncached", rom));
	OwDev* again = ow.find(rom);
	ASSERT_NE(again, nullptr);
	EXPECT_NE(again, dev);
	EXPECT_FALSE(again->removed);
	EXPECT_EQ(again->name, "");
	EXPECT_TRUE(dir_has("/", rom));

	// bad input
	for (const char* bad : { "", "-" , "abc", "-29.0701F8FE6677F4" })
		EXPECT_EQ(fs_ops.write("/settings/unplug", bad, strlen(bad), 0, nullptr), -EINVAL) << bad;

	plugins.remove("faulty");
}

// a sensor's own room, for the web page: kept like a pin's room
TEST_F(FsTest, DeviceRoom) {
	char buf[64] = {};
	int res;

	ow.update_device(1, "28.0501FAFE6677A0");
	ow.update_data();
	OwDev* dev = ow.find(0x280501FAFE6677A0);
	ASSERT_NE(dev, nullptr);

	res = fs_ops.read("/28.0501FAFE6677A0/room", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 1);
	EXPECT_STREQ(buf, "\n");
	res = fs_ops.write("/28.0501FAFE6677A0/room", "Kitchen\n", 8, 0, nullptr);
	EXPECT_EQ(res, 8);
	res = fs_ops.read("/28.0501FAFE6677A0/room", buf, sizeof(buf), 0, nullptr);
	EXPECT_EQ(res, 8);
	EXPECT_STREQ(buf, "kitchen\n");
	// not a path element
	res = fs_ops.write("/28.0501FAFE6677A0/room", "living room", 11, 0, nullptr);
	EXPECT_EQ(res, -EINVAL);

	// listed with the sensor, stored with the device config
	bool found = false;
	for (const auto& t : ow.temps()) {
		if (t.rom != "28.0501FAFE6677A0")
			continue;
		found = true;
		EXPECT_EQ(t.room, "kitchen");
	}
	EXPECT_TRUE(found);
	json j = dev->to_json();
	EXPECT_EQ(j["room"], "kitchen");
	ds1820 restored;
	restored.from_json(j);
	EXPECT_EQ(restored.room, "kitchen");

	// cleared again, and then not in the config at all
	res = fs_ops.write("/28.0501FAFE6677A0/room", "\n", 1, 0, nullptr);
	EXPECT_EQ(res, 1);
	EXPECT_FALSE(dev->to_json().contains("room"));
}
