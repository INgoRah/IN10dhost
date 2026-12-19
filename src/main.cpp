#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <cerrno>
#include <cstring>
#ifdef GPIOD_V2
#include <gpiod.h>
#endif
#include <poll.h>
#include <time.h>
#include <sched.h>
#include <csignal>
#include <iostream>
/* threading */
#include <atomic>
#include <chrono>
#include <sys/eventfd.h>

#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <fuse3/fuse.h>
#include <filesystem>

#include "main.h"
#include "version.h"
#include "fs.h"
#include "ds2482.h"
#include "ow_devices.h"
#include "ds2408.h"
#include "switch_handler.h"
#include "ard_i2c.h"
#include "cli.h"
#include "plugins.h"

extern Plugins plugins;

Logger logger;

// The global Cli instance (cli) lives in cli.cpp: pure argv handling,
// with no FUSE/GPIO/hardware dependency, so it's reachable from GTest
// too (main.cpp itself is swapped out for test/main.cpp in TESTING
// builds).
struct gpiod_chip *chip;
#ifdef GPIOD_V2
struct gpiod_line_info *linfo;
struct gpiod_line_request *line;
#else
struct gpiod_line *line;
#endif

extern void fs_init(fuse_operations* fs_ops);
extern void fs_stop();

/* the signal that stopped the daemon, 0 for none */
static volatile sig_atomic_t stop_signal = 0;

/* systemd's SIGTERM (and ^C, a hang-up) is an orderly stop: the loop
   ends, the file system goes away (libfuse unmounts lazily, open files
   do not keep it), the config is saved, exit 0. With libfuse's own
   handler fuse_main() would return 8 for it, read as a crash. */
static void stop_handler(int sig)
{
	stop_signal = sig;
	fs_stop();
}

/* installed before fuse_main(): libfuse sets its own handlers only
   where a signal has the default one */
static void stop_handlers_set()
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = stop_handler;
	sigemptyset(&sa.sa_mask);
	// no SA_RESTART: the read() on /dev/fuse returns, the loop sees it
	for (int sig : { SIGTERM, SIGINT, SIGHUP })
		if (sigaction(sig, &sa, nullptr) != 0)
			perror("sigaction");
}

struct fuse_operations fs_ops = {};
DS2482 ds("/dev/i2c-0", 0x18);
OwDevices ow(&ds);
SwitchHandler swHdl (&ow);

using HrClock = std::chrono::high_resolution_clock;

void segfault_handler(int signal)
{
	std::cerr << "Caught segmentation fault (signal " << signal << ")\n";

	std::exit(signal); // Gracefully terminate
}

std::atomic<bool> running{true};
int wake_fd;

/* max. status reads in one go, retry interval if still pending */
#define ARD_MAX_READS 10
#define ARD_RETRY_MS 100

#ifdef USE_GPIO
/* The Arduino holds the (active low) interrupt line low until its alarm
   status is read, 0x40 in the status tells more is queued. Service it as
   long as the line is low or more is queued: an edge can get lost (e.g.
   raised again while servicing), but the level cannot.
   Returns true if still pending (line stuck low / Arduino not answering),
   then waiting for the next edge would wait forever. */
static bool arduino_service(Ard_i2c* arduino)
{
	static bool stuck_warned = false;
	int i, more = 0;

	for (i = 0; i < ARD_MAX_READS; i++) {
		if (more <= 0 &&
		    gpiod_line_request_get_value(line, cli.gpio_pin) !=
		    GPIOD_LINE_VALUE_INACTIVE) {
			stuck_warned = false;
			return false;
		}
		ds.log_event(STATE_EVENT, 0);
		more = arduino->interrupt();
	}
	if (!stuck_warned) {
		logger.warn("Arduino interrupt line stays low");
		stuck_warned = true;
	}
	// not in host mode (started after us, reset by its watchdog) it
	// keeps the line low for events nobody fetches
	arduino->mode_check();
	return true;
}
#endif

void background_worker()
{
	Ard_i2c* arduino = nullptr;
#ifdef USE_GPIO
	struct pollfd fds[2];
	struct gpiod_edge_event_buffer *event_buffer = nullptr;
	nfds_t nfds = 1;
#endif
	// cli.gpio_pin == 0 (--gpio-pin=0), a failed setup_gpio(), or no Arduino
	// device configured on the bus all mean "no GPIO edge fd to watch";
	// the device-polling loop below is identical either way, it just
	// doesn't get the extra fd to also watch for interrupts on.
	arduino = (Ard_i2c*)ow.find(0, 9, 0xAD);
	if (arduino)
		arduino->set_mode(0x10);
#ifdef USE_GPIO
	if (cli.gpio_pin != 0 && line != nullptr) {
		if (!arduino) {
			// TODO restart working after search
			logger.warn("No arduino device, GPIO edge handling disabled");
		} else {
			event_buffer = gpiod_edge_event_buffer_new(16);
			fds[1].fd = gpiod_line_request_get_fd(line);
			nfds = 2;
			logger.info("periodic worker started on GPIO pin " + std::to_string(cli.gpio_pin));
		}
	}
	if (nfds == 1)
		logger.info("periodic worker started, GPIO inactive");
#else
	struct pollfd fds[1];
	const nfds_t nfds = 1;
	logger.info("periodic worker started, built without GPIO support");
#endif
	if (arduino)
		arduino->interrupt();
	fds[0].fd = wake_fd;

	int ret;
	int tm;
	int timeout = ow.get_poll();
	bool retry = false;

	if (timeout == 0)
		timeout = -1;
	else
		timeout *= 1000;

	while (running.load()) {
		// Single, GPIO-independent device-polling cadence: block for up
		// to the next due poll, then run it - identical whether GPIO is
		// active, deactivated, or not built in at all. When GPIO *is*
		// active, fds[1] rides along on the same poll() call so a wire
		// interrupt is serviced immediately rather than waiting out tm.
		tm = (timeout == -1) ? ow.poll_time() : std::min(ow.poll_time(), timeout);

		fds[0].events = POLLIN;
		retry = false;
#ifdef USE_GPIO
		if (nfds == 2) {
			fds[1].events = POLLIN | POLLERR;
			// a missed edge leaves the line low: poll() would
			// never wake up for it, so check the level first and
			// do not wait for an edge while still pending
			if (arduino_service(arduino) &&
			    (tm < 0 || tm > ARD_RETRY_MS)) {
				retry = true;
				tm = ARD_RETRY_MS;
			}
		}
#endif
		ret = poll(fds, nfds, tm);
#ifdef USE_GPIO
		if (nfds == 2 && ret > 0 && (fds[1].revents & POLLIN)) {
			// consume the pending edges before servicing, so an edge
			// raised meanwhile is kept for the next poll()
			gpiod_line_request_read_edge_events(line, event_buffer, 16);
			arduino_service(arduino);
		}
#endif
		// no GPIO edge to wait for: service the Arduino on every wake,
		// if there is one on the bus at all
		if (line == nullptr && arduino) {
			for (int i = 0; i < ARD_MAX_READS; i++)
				// coverity[sleep] - bus mutex must be held
				if (arduino->interrupt() <= 0)
					break;
		}
		// a shortened wait (Arduino retry) is not a due device poll
		if (ret == 0 && !retry) {
			// a restarted Arduino handles the alarms itself again,
			// with or without its line telling
			if (arduino)
				arduino->mode_check();
			ds.log_event(STATE_POLL, tm);
			ow.dev_poll();
			ow.alarm_poll();
		}
		// External wake (CLI / FUSE)
		if (ret > 0 && (fds[0].revents & POLLIN)) {
			uint64_t v;
			// clears the event; non-blocking, EAGAIN means nothing pending.
			// An eventfd read is all 8 bytes or an error, anything else is
			// unexpected, and v is not used either way.
			ssize_t n = read(wake_fd, &v, sizeof(v));
			if (n < 0) {
				if (errno != EAGAIN)
					logger.warn(std::format("wake fd read failed: {}", strerror(errno)));
			} else if (n != (ssize_t)sizeof(v)) {
				logger.warn(std::format("wake fd short read: {} bytes", n));
			}
		}
	}
	printf("Background worker exiting.\n");
}

void setup_gpio()
{
#ifdef USE_GPIO
	if (cli.gpio_pin == 0) {
		logger.info("GPIO deactivated (--gpio-pin=0)");
		return;
	}
	chip = gpiod_chip_open("/dev/gpiochip0");
	if (!chip) {
		perror("gpiod_chip_open");
		return;
	}
#ifdef GPIOD_V2
	struct gpiod_line_config *cfg = gpiod_line_config_new();
	unsigned int offsets = (unsigned int)cli.gpio_pin;
	struct gpiod_line_settings *settings;
	settings = gpiod_line_settings_new();
	gpiod_line_settings_set_direction(settings, GPIOD_LINE_DIRECTION_INPUT);
	gpiod_line_settings_set_edge_detection(settings, GPIOD_LINE_EDGE_FALLING);
	gpiod_line_config_add_line_settings(cfg, &offsets, 1, settings);

	/* Request line */
	line = gpiod_chip_request_lines(chip, NULL, cfg);
	gpiod_line_config_free(cfg);
	if (!line) {
		perror("gpiod_chip_request_lines");
		gpiod_chip_close(chip);
		chip = nullptr;
		return;
	}
#else
#error not tested/supported
	line = gpiod_chip_get_line(chip, cli.gpio_pin);  // GPIO number
	if (!line)
		perror("gpiod_chip_get_line");
	if (gpiod_line_request_both_edges_events(
		line,
		"ds2482-daemon") < 0) {
		perror("gpiod_line_request");
	}
#endif
	int state = gpiod_line_request_get_value(line, cli.gpio_pin);
	logger.debug("GPIO set up on pin " + std::to_string(cli.gpio_pin) + ", state=" + std::to_string(state));
#endif
}

string setup()
{
	string f;

	setup_gpio();
	wake_fd = eventfd(0, EFD_NONBLOCK);

	if (cli.data_path.empty()) {
		f = std::filesystem::current_path();
		f = f + "/data.json";
	} else {
		f = cli.data_path;
	}
	logger.info("Data file: " + f);
	logger.set_level(LogLevel::INFO);
	// every event line and data point to the plugins, see ACT_EVENT
	logger.set_event_sink([](const std::string& line, bool logged) {
		plugins.event_push(line, logged);
	});
	fs_init(&fs_ops);
	// resets dev_list/cache.devices/timers to a clean slate; must run
	// before load() populates them, not after (it would wipe out
	// everything load() just loaded)
	ow.init();
	// also when loading fails (no file yet): settings/save and the save
	// timer write there
	ow.set_data_path(f);
	ow.set_log_dir(cli.log_dir);
	try {
		ow.load(f.c_str());
	}
	catch (const std::exception& e) {
		printf("loading failed %s\n" , e.what());
		// create default config
	}
	// before the first use of the DS2482: the Arduino off the buses
	Ard_i2c* arduino = (Ard_i2c*)ow.find(0, 9, 0xAD);
	if (arduino)
		arduino->takeover(0x10);
	ow.begin(cli.soft_start);
	swHdl.begin(&ds);
	/* The devices keep their power-on status until it is cleared here:
	   it tells a power-up of the system from a restart of in10dfs.
	   Handled right away, not with the first alarm or poll. */
	int power_on = 0;
	// coverity[sleep] - the restore holds the device lock for its 1-Wire writes
	int resets = ow.resets_handle(&power_on);
	if (power_on)
		logger.info(std::format("Start after a power-up: {} devices report a power-on reset", power_on));
	else
		logger.info("Start with the devices running (no power-on reset reported)");
	if (resets > power_on)
		logger.warn(std::format("{} devices were reset by their watchdog before the start", resets - power_on));

	return f;
}

void enable_rt(void)
{
	struct sched_param param;
	memset(&param, 0, sizeof(param));
	param.sched_priority = 80;  // 1–99

	if (sched_setscheduler(0, SCHED_FIFO, &param) < 0) {
		perror("sched_setscheduler");
	}
}

int main(int argc, char* argv[])
{
	int ret;
	string f;

	//std::signal(SIGSEGV, segfault_handler);
	printf("Starting IN10dhost daemon %s...\n", version_string());
	cli.parse(argc, argv);
	if (cli.help_requested) {
		// -h/--help was deliberately left in argv by cli.parse(), so
		// fuse_main() below also prints its own help for FUSE's own
		// options; skip everything else (RT priority, GPIO/DS2482/
		// switch setup, the worker thread) since none of that matters
		// for a --help invocation.
		cli.print_help();
		fs_init(&fs_ops);
		return fuse_main(argc, argv, &fs_ops, nullptr);
	}
	logger.info("GPIO pin: " + std::to_string(cli.gpio_pin) + (cli.gpio_pin == 0 ? " (deactivated)" : ""));
	if (cli.soft_start)
		logger.info("Soft start requested"); // TODO: not yet acted on
	enable_rt();
	f = setup();
	stop_handlers_set();
	std::thread worker(background_worker);
	ret = fuse_main(argc, argv, &fs_ops, nullptr);
	if (stop_signal) {
		logger.info(std::format("stopped by signal {} (fuse_main {})", (int)stop_signal, ret));
		ret = 0;
	} else
		printf("fuse ended with %d\n", ret);
	// trigger wake up of thread
	uint64_t v = 1;
	if (write(wake_fd, &v, sizeof(v)) < 0) // Triggers fds[0]
		perror("write wake_fd");
	try {
		running.store(false);
		worker.join();
	}catch (const std::exception& e) {
		printf("worker stopping failed with an exception: %s\n", e.what());
	}
	// the trace of the last minutes, for a look after the restart
	ow.log_save();
	try {
		// failures are logged by save() itself
		if (ow.save(f) != 0)
			printf("Failed to save config %s\n", f.c_str());
	} catch (const std::exception& e) {
		printf("Failed to save config: %s\n", e.what());
	}
#ifdef USE_GPIO
	if (line)
		gpiod_line_request_release(line);
	if (chip)
		gpiod_chip_close(chip);
#endif
	auto arduino = (Ard_i2c*)ow.find(0, 9, 0xAD);
	if (arduino)
		arduino->set_mode(MODE_ALRAM_POLLING | MODE_ALRAM_HANDLING | MODE_AUTO_SWITCH);

	return ret;
}
