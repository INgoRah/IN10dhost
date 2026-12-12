/*
 * The test cases that may see the private members of the daemon's
 * classes (gtest FRIEND_TEST), one list per class. The headers include
 * this file only in a TESTING build: a test case added here does not
 * touch the daemon's own build, its binary stays the same.
 */
#pragma once
#include <gtest/gtest_prod.h>

/* ard_i2c.h */
#define TEST_FRIENDS_ARD_I2C \
	FRIEND_TEST(FsTest, ArduinoPower); \
	FRIEND_TEST(FsTest, ArduinoEnergy); \
	FRIEND_TEST(DevTest, ArduinoMeter);

/* ds1820.h */
#define TEST_FRIENDS_DS1820 \
	FRIEND_TEST(DevTest, Ds1820FastPolling); \
	FRIEND_TEST(DevTest, Ds1820Humidity); \
	FRIEND_TEST(PluginsTest, WebState); \
	FRIEND_TEST(DevTest, Ds1820PollConvertThenRead); \
	FRIEND_TEST(DevTest, Ds1820AlarmReadsOnly); \
	FRIEND_TEST(DevTest, Ds1820CrcRetry); \
	FRIEND_TEST(DevTest, Ds1820TempEvent); \
	FRIEND_TEST(DevTest, Ds1820Window); \
	FRIEND_TEST(FsTest, Ds1820WindowRoom); \
	FRIEND_TEST(PluginsTest, HeatingScript);

/* ds2408.h */
#define TEST_FRIENDS_DS2408 \
	FRIEND_TEST(FsTest, Ds2408Watchdog); \
	FRIEND_TEST(PluginsTest, HeatingScript); \
	FRIEND_TEST(PluginsTest, WebState); \
	FRIEND_TEST(PluginsTest, FritzboxWlanAuto); \
	FRIEND_TEST(PluginsTest, Ds2408DeviceSwitched); \
	FRIEND_TEST(PluginsTest, HueBridge); \
	FRIEND_TEST(FsTest, StaleDevice); \
	FRIEND_TEST(FsTest, Ds2408PowerOn); \
	FRIEND_TEST(PluginsTest, JsEngineDs2408Calls); \
	FRIEND_TEST(FsTest, Ds2408RegReadCrc); \
	FRIEND_TEST(FsTest, Ds2408WatchdogNoAlarm); \
	FRIEND_TEST(FsTest, Ds2408Firmware); \
	FRIEND_TEST(FsTest, Ds2408WriteErrors); \
	FRIEND_TEST(FsTest, Ds2408UncachedRead);

/* ds2450.h */
#define TEST_FRIENDS_DS2450 \
	FRIEND_TEST(FsTest, Ds2450PollNotifiesPlugins); \
	FRIEND_TEST(FsTest, Ds2450VoltAll);

/* logger.h */
#define TEST_FRIENDS_LOGGER \
	FRIEND_TEST(main, Logging);

/* switch_handler.h */
#define TEST_FRIENDS_SWITCH_HANDLER \
	FRIEND_TEST(LLSwTest, ll_funcs);
