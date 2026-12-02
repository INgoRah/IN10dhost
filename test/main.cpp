#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <csignal>
#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "logger.h"
#include "main.h"
#include "fs.h"
#include "ds2482.h"
#include "ow_devices.h"
#include "ds2408.h"
#include "switch_handler.h"
#include "ard_i2c.h"

class MockOwDev : public DS2482 {
public:
	MockOwDev(const std::string& i2c_dev, int address) { (void)i2c_dev; (void)address; };
	MOCK_METHOD(int, read, (), ());
	MOCK_METHOD(int, write, (const uint8_t *buf, uint16_t count), ());
};

Logger logger;
DS2482 ds("/dev/i2c-0", 0x18);
OwDevices ow(&ds);
SwitchHandler swHdl (&ow);
Ard_i2c arduino;

extern int test_devices();
extern int test_fs();

void segfault_handler(int signal)
{
	std::cerr << "Caught segmentation fault (signal " << signal << ")\n";
	std::exit(signal); // Gracefully terminate
}

TEST(main, LoadJson)
{
	bool ok = false;
	string f = std::filesystem::current_path();
	LogLevel lvl = logger.get_level();
	try {
		ow.load("invalid.json");
	}
	catch (const std::exception& e) {
		// loading failed as expected
		ok = true;
	}
	EXPECT_EQ(ok, true);

	f = f + "/test/data.json";
	ow.init();
	try {
		ow.load(f.c_str());
		ok = true;
	}
	catch (const std::exception& e) {
		logger.error(std::format("loading failed %s\n", e.what()));
		ok = false;
	}
	EXPECT_EQ(ok, true);
	ow.begin();
	// set log level back if changed by test
	logger.set_level(lvl);
	ow.save(f);
	// todo check if file exists
	EXPECT_EQ(0, 0);
	ow.init();
}

TEST(main, InitSequence)
{
	bool ok = false;
	string f = std::filesystem::current_path();
	LogLevel lvl = logger.get_level();
	logger.info("loading data");
	f = f + "/test/devs_data.json";
	try {
		ow.load(f.c_str());
		ok = true;
	}
	catch (const std::exception& e) {
		logger.error(std::format("loading failed %s\n", e.what()));
		ok = false;
	}
	logger.info("init ow");
	ow.init();
	logger.info("begin 1wire");
	ow.begin();
	EXPECT_EQ(ok, true);
	// set log level back if changed by test
	logger.set_level(lvl);
}

TEST(main, Logging)
{
	LogLevel lvl = logger.get_level();
	// full coverage in logger
	logger.set_level(LogLevel::VERBOSE);
	logger.error("test error meesage");
	logger.warn("test warn meesage");
	logger.debug("test debug message");
	logger.info("test info message");
	logger.verbose("test verbose message");
	logger.log(LogLevel::NONE, "test unkown meesage");
	logger.set_level(lvl);
#ifndef NO_TERM
	EXPECT_EQ(logger.levelToString(LogLevel::DEBUG), "DEBUG");
	EXPECT_EQ(logger.levelToString(LogLevel::VERBOSE), "VERBOSE");
	EXPECT_EQ(logger.levelToString(LogLevel::INFO), "INFO");
	EXPECT_EQ(logger.levelToString(LogLevel::WARN), "WARN");
	EXPECT_EQ(logger.levelToString(LogLevel::ERROR), "ERROR");
	EXPECT_EQ(logger.levelToString(LogLevel::EVENT), "EVENT");
	EXPECT_EQ(logger.levelToString(LogLevel::NONE), "UNKNOWN");
#endif
	EXPECT_EQ(Logger::kv("room", "Hall"), " room=Hall");
	EXPECT_EQ(Logger::kv("room", ""), " room=\"\"");
	EXPECT_EQ(Logger::kv("room", "Living room"), " room=\"Living room\"");
	EXPECT_EQ(Logger::kv("name", "a\"b=c"), " name=\"a\\\"b=c\"");
	// EVENT: shown from level 5 on, below the warnings
	logger.set_level(LogLevel::EVENT);
	testing::internal::CaptureStdout();
	logger.event("test event");
	logger.info("test info");
	logger.set_level(LogLevel::WARN);
	logger.event("hidden event");
	std::string out = testing::internal::GetCapturedStdout();
	logger.set_level(lvl);
	EXPECT_NE(out.find("test event"), std::string::npos) << out;
	EXPECT_EQ(out.find("test info"), std::string::npos) << out;
	EXPECT_EQ(out.find("hidden event"), std::string::npos) << out;
}

int main(int argc, char* argv[])
{
	int ret;
	std::signal(SIGSEGV, segfault_handler);
	logger.set_level(LogLevel::ERROR);
	::testing::InitGoogleTest(&argc, argv);
	ret = RUN_ALL_TESTS(); // This one line finds and runs every TEST() in the binary
	return ret;
}
