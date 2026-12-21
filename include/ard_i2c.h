#include <ctime>
#include <stdint.h>
#ifdef TESTING
#include "../test/friends.h"
#endif
#include "ow_devices.h"
#include "fs_table.h"

int i2c_write(int fd, uint8_t cmd);
int i2c_write_data(int fd, uint8_t* buf, uint16_t size);
uint8_t i2c_read(int fd);
int i2c_read_data(int fd, uint8_t* buf, uint16_t size);

class Ard_i2c : public OwDev{
	private:
		// Assuming ad_fd and other globals are defined elsewhere
		uint8_t lastSeq = 0xff;
		int power = 0;
		int mode = 0;
		int power_total = 0;
		// energy per hour and per day: power_total at the start of
		// the running hour/day, and which hour/day that is ("YYYY-MM-DD"
		// and "YYYY-MM-DDTHH", local time); saved with the config, so a
		// restart within the hour/day does not cut it short
		std::string hour_key, day_key;
		int hour_start = -1, day_start = -1;
		// Wh of the last complete hour/day, -1 before the first
		int last_hour_wh = -1, last_day_wh = -1;
		// the running hour/day began before in10dfs ran: less counted
		bool hour_partial = false, day_partial = false;
		// the day of last_day_wh, and whether it was counted in part
		std::string last_day_key;
		bool last_day_partial = false;
		// energy_tick() ran since the start
		bool ticked = false;
		// when the config was saved last (in10dfs stopped), 0 unknown
		long long saved_at = 0;
		// timestamp of the last power-meter impulse, used to turn the
		// interval between impulses into an estimated wattage
		HrClock::time_point last_imp{};
		// running min/max/average of how long interrupt handling takes,
		// tracked across the lifetime of the daemon; exposed via fs_read
		std::chrono::milliseconds min_dur{std::chrono::milliseconds::max()};
		std::chrono::milliseconds max_dur{std::chrono::milliseconds::zero()};
		std::chrono::milliseconds sum_dur{std::chrono::milliseconds::zero()};
		uint32_t dur_count = 0;
		uint8_t read();
		void write(uint8_t cmd);
		void write_data(uint8_t cmd, uint8_t data);
		int read_buffer(uint8_t* buf, int len);
		// fs_table.h handlers
		int r_mode(char* buf, size_t size, bool uncached, int idx);
		int w_mode(const char* buf, size_t size, int idx);
		int r_power(char* buf, size_t size, bool uncached, int idx);
	public:
		/* The meter: power now in W, total in Wh; false before the first
		   impulse. power is from the time between the last two impulses,
		   capped by the time since the last one: without a new impulse
		   (2 Wh) the power cannot have been higher than that. */
		bool meter_get(int& w, int& total) const;
		/* Wh of today up to now and of yesterday, -1 when not known
		   (no day started yet, yesterday not counted to its end); the
		   flags tell a day in10dfs did not run all of. now: for tests. */
		void meter_days(int& today, bool& today_partial, int& yesterday, bool& yesterday_partial,
			std::time_t now = 0) const;
	private:
		int r_pow_total(char* buf, size_t size, bool uncached, int idx);
		int r_last_hour(char* buf, size_t size, bool uncached, int idx);
		int r_last_day(char* buf, size_t size, bool uncached, int idx);
		int w_pow_total(const char* buf, size_t size, int idx);
		int w_test(const char* buf, size_t size, int idx);
		int r_int_min(char* buf, size_t size, bool uncached, int idx);
		int r_int_max(char* buf, size_t size, bool uncached, int idx);
		int r_int_avg(char* buf, size_t size, bool uncached, int idx);
		static const FsEntry<Ard_i2c> table[];
		static const size_t n_table;
#ifdef TESTING
		// GTest testing support
		TEST_FRIENDS_ARD_I2C
#endif
	public:
		using OwDev::OwDev;
		using OwDev::type;
		Ard_i2c();
		Ard_i2c(std::string rom);
		json to_json() const override;
		virtual void from_json(const json& j);
		void set_mode(int mode);
		/* The Arduino starts in the mode of its EEPROM (its own alarm
		   handling, as a second master on the DS2482) and does not
		   report alarms the host way then: started or reset after
		   in10dfs it is set to our mode again. False if it does not
		   answer. */
		bool mode_check();
		/* At the start of in10dfs, before it uses the DS2482: sets the
		   mode and, if the Arduino was not in it (it handled the buses
		   itself), gives it the time to end what it is doing there. */
		void takeover(int mode);
		std::vector<string> fs_dir(string& path) const override;
		int fs_attr(string& path) const override;
		int fs_read(string& path, char* buf, size_t size, bool uncached = false) override;
		int fs_write(string& path, const char* buf, size_t size) override;

		void begin(bool soft=false) override;
		void end();
#if 0
		void events(int fd, OwDevices* ow);
#endif
		int interrupt();
		/* Called every second with the local time: at the end of an
		   hour logs "power hour=<HH> wh=<n> total=<Wh>", at midnight
		   also "power day=<date> wh=<n> total=<Wh>", and keeps them for
		   power_last_hour / power_last_day. */
		void energy_tick(std::time_t now);
};