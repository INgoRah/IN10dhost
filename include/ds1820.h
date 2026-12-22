#include <deque>
#include <optional>
#include "ow_devices.h"
#include "interface/ds1820.h"
#include "fs_table.h"
#ifdef TESTING
#include "../test/friends.h"
#endif

#define DS1820_CFG_SIZE 8

/* Faster polling while the temperature changes (e.g. an open window):
   a reading more than fast_delta K off the one before switches to
   polling every poll / fast_factor seconds, until DS1820_FAST_SETTLED
   readings in a row stayed within fast_delta K. Defaults of the json
   config's "fast_delta" and "fast_factor"; a factor of 1 or a delta of
   0 keeps the poll interval as is. */
#define DS1820_FAST_DELTA 0.2f
#define DS1820_FAST_FACTOR 5
#define DS1820_FAST_SETTLED 3
/* A poll starts the conversion and reads it this much later (a DS18B20
   needs up to 750 ms at 12 bit, the owSlave measures once the bus is
   idle for ~100 ms); intervals below twice that convert and read at
   once */
#define DS1820_CONV_MS 1000L
/* A reading that failed (scratchpad CRC wrong, nothing on the bus):
   a new cycle (convert, read) DS1820_RETRY_MS after it, at most
   DS1820_RETRIES times, then the interval again */
#define DS1820_RETRY_MS 1000L
#define DS1820_RETRIES 2
/* The event lines of the temperature (Logger::event()): at most one
   per DS1820_EVENT_MIN_S, when it moved by DS1820_EVENT_DELTA since the
   last one, else after DS1820_EVENT_MAX_S anyway */
#define DS1820_EVENT_MIN_S 900
#define DS1820_EVENT_MAX_S 3600
#define DS1820_EVENT_DELTA 0.2f
/* Open window: a reading DS1820_WINDOW_DROP K or more below the highest
   of the last DS1820_WINDOW_SPAN_S seconds, falling at least
   DS1820_WINDOW_RATE K a minute since the last reading near (0.1 K) the
   highest; with a humidity drop of
   DS1820_WINDOW_HUM % at the same time 2/3 of the drop do. The next
   reading has to agree (no single bad one). Closed again when it rose
   twice in a row after its lowest, or made no new low for
   DS1820_WINDOW_FLAT_S. None detected for DS1820_WINDOW_HOLD_S after,
   while the room warms up again. Open longer than DS1820_WINDOW_LONG_S
   is an event of its own. Defaults of the json config's "window_drop"
   (0: off), "window_hum" and "window_span". */
#define DS1820_WINDOW_DROP 0.6f
#define DS1820_WINDOW_HUM 8
#define DS1820_WINDOW_SPAN_S 600
#define DS1820_WINDOW_RATE 0.1f
#define DS1820_WINDOW_FLAT_S 600
#define DS1820_WINDOW_HOLD_S 900
#define DS1820_WINDOW_LONG_S 1800

class ds1820 : public OwDev, public IDS1820 {
	private:
		uint8_t scratchPad[9] = {};
		uint8_t cfg[DS1820_CFG_SIZE] = {};
		float temp = 21.5f;
		uint8_t hum = 50;
		// the last temp_read(1) got the scratchpad
		bool temp_ok = false;
		// poll() started a conversion, the next poll reads it
		bool converting = false;
		// the reading of the last cycle failed, retries since
		int retries = 0;
		// adaptive polling, see DS1820_FAST_DELTA
		float fast_delta = DS1820_FAST_DELTA;
		int fast_factor = DS1820_FAST_FACTOR;
		bool fast = false;
		// the reading before, while fast the one the settling counts from
		std::optional<float> last_temp;
		float settle_ref = 0;
		int settled = 0;
		void poll_adapt(float t);
		// the temperature and the time of the last event line
		std::optional<float> ev_temp;
		HrClock::time_point ev_time;
		// the event line of a reading, when due, see DS1820_EVENT_MIN_S
		void temp_event(HrClock::time_point now);
		// reads the last conversion: adapts the polling, logs a change
		void reading();
		// open window detection, see DS1820_WINDOW_DROP
		float window_drop = DS1820_WINDOW_DROP;
		int window_hum = DS1820_WINDOW_HUM;
		int window_span = DS1820_WINDOW_SPAN_S;
		struct Sample {
			HrClock::time_point t;
			float temp;
			int hum;	// -1 without humidity
		};
		std::deque<Sample> win_hist;
		bool win_open = false;
		bool win_pending = false;
		bool win_long = false;
		float win_min = 0, win_prev = 0, win_drop = 0;
		int win_rises = 0, win_hum_from = -1, win_hum_to = -1;
		HrClock::time_point win_since, win_low_at, win_hold;
		void window_check(float t, int h, HrClock::time_point now);
		void window_event(bool open, HrClock::time_point now);
		int r_window(char* buf, size_t size, bool uncached, int idx);
		// poll_interval, while fast divided by fast_factor
		long interval_ms() const;
		long poll_ms() const override;
		// fs_table.h handlers
		int r_temperature(char* buf, size_t size, bool uncached, int idx);
		int r_humidity(char* buf, size_t size, bool uncached, int idx);
		int r_cfg(char* buf, size_t size, bool uncached, int idx);
		int w_cfg(const char* buf, size_t size, int idx);
		static const FsEntry<ds1820> table[];
		static const size_t n_table;
#ifdef TESTING
		TEST_FRIENDS_DS1820
		// GTest: the next that many scratchpad reads get a wrong CRC
		int sim_crc_fail = 0;
#endif

	public:
		using OwDev::OwDev;
		using OwDev::type;
		ds1820() { temp = 21.5f; hum = 50; type = "ds1820"; };
		ds1820(std::string rom) : OwDev(std::move(rom)) { temp = 21.5f; hum = 50;type = "ds1820"; };
		int poll();
		int alarm_poll() override;

		std::vector<string> fs_dir(string& path) const override;
		int fs_attr(string& path) const override;
		int fs_read(string& path, char* buf, size_t size, bool uncached = false) override;
		int fs_write(string& path, const char* buf, size_t size) override;
		void from_json(const json& j) override;
		json to_json() const override;

		/* the last reading, without bus access: false while there is
		   no good one */
		bool temp_get(float& t) const { auto lk = lock(); t = temp; return temp_ok; }
		/* the humidity of the last reading, false for a sensor that
		   sends none: a real DS18B20 has 0xff in that byte */
		bool hum_get(int& h) const { auto lk = lock(); h = hum; return temp_ok && hum <= 100; }
		/* an open window detected by this sensor, see DS1820_WINDOW_DROP */
		bool window_get() const { auto lk = lock(); return win_open; }

		// IDS1820
		float temp_read(const uint8_t flag);
		int cfg_read();
		int cfg_write(const uint8_t* data, int len = DS1820_CFG_SIZE);
};
