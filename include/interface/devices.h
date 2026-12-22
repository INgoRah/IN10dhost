#pragma once
#include <string>
#include <vector>
#include "pin.h"

class IDev {
public:
	virtual ~IDev() {}
	/* copies: the device may be renamed from another thread at any time,
	   a pointer into it would not stay valid */
	virtual std::string get_type() const = 0;
	virtual std::string get_name() const = 0;
};

/* A pin that was given a role, see IDevices::pins(). A copy, taken under
   the device lock; name is what the pin is shown as, "PIO.<n>" while it
   has none. */
struct PinInfo : Pin {
	std::string rom;
	int pin = 0;
	/* configured as an output; only outputs are switched by role */
	bool output = false;
	/* a PWM output (func PWM): dimmed by level (Pin::level, percent)
	   rather than switched */
	bool pwm = false;
	/* an output: whether it is on as far as known; an input: its sensed
	   level, as sensed.<n> reports it */
	bool on = false;
};

/* A temperature sensor, see IDevices::temps(). A copy of what the last
   poll read, no bus access. */
struct TempInfo {
	std::string rom;
	/* what it is shown as, the rom while it has no name */
	std::string name;
	/* the device's own room, empty for none */
	std::string room;
	float temp = 0;
	/* the last reading was good; temp means nothing while false */
	bool ok = false;
	/* relative humidity in %, -1 for a sensor without one (an owSlave
	   sends it in the scratchpad, a real DS18B20 does not) */
	int hum = -1;
	/* not polled, see status/stale */
	bool stale = false;
	/* the sensor sees an open window (a sudden temperature drop) */
	bool window = false;
};

/* A power meter (impulses of an electricity meter), see
   IDevices::meters() */
struct MeterInfo {
	std::string rom;
	std::string name;
	/* the power now in W, estimated from the time between impulses */
	int power = 0;
	/* the energy counted, Wh */
	int total = 0;
	/* an impulse came since the start; power means nothing before */
	bool seen = false;
	/* Wh of today up to now and of yesterday, -1 when not known; the
	   flags: in10dfs did not run all of that day, less was counted */
	int today = -1;
	bool today_partial = false;
	int yesterday = -1;
	bool yesterday_partial = false;
};

class IDevices {
public:
	virtual ~IDevices() {};
    virtual IDev* get_dev(uint64_t targetCode) = 0;
	/* every pin with a role, or with PinRole::none for any role */
	virtual std::vector<PinInfo> pins(PinRole role = PinRole::none) = 0;
	/* Switches every output pin with that role on or off, leaving the
	   ones already there alone. Returns how many could not be
	   switched, 0 when all went fine. */
	virtual int role_switch(PinRole role, bool on) = 0;
	/* The astro flag of the switches (see SW_COND_DARK): true from
	   sunset to sunrise. With a room (a room name, see room_parse())
	   that room's own flag, which its pins' switches go by instead. */
	virtual void dark_set(bool dark, const std::string& room) = 0;
	/* the room follows the astro flag again */
	virtual void dark_clear(const std::string& room) = 0;
	/* the flag in effect, for a room its own or else the astro flag */
	virtual bool is_dark(const std::string& room) = 0;
	/* every temperature sensor with its last reading */
	virtual std::vector<TempInfo> temps() = 0;
	/* every power meter */
	virtual std::vector<MeterInfo> meters() = 0;
};
