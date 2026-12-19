#ifndef _LOGGER_H
#define _LOGGER_H

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#ifdef TESTING
#include "../test/friends.h"
#endif

enum class LogLevel {
    VERBOSE = 8,
    DEBUG = 7,
    INFO = 6,
    /* what happened in the house (a button, motion, a light switched,
       a temperature), for a history of it: one line each, "<kind>
       key=value ...", see Logger::kv(). syslog's notice: between
       warnings and info, so level 5 shows them without the info. */
    EVENT = 5,
    WARN = 4,
    ERROR = 3,
    NONE = 0
};

class ILogger {
public:
    virtual ~ILogger() {}
    virtual LogLevel get_level() = 0; // Pure virtual
    virtual void info(const std::string& msg) = 0;
    virtual void debug(const std::string& msg) = 0;
    virtual void verbose(const std::string& msg) = 0;
    virtual void error(const std::string& msg) = 0;
    virtual void warn(const std::string& msg) = 0;
    // last, so the slots before stay where plugins built before expect them
    virtual void event(const std::string& msg) = 0;
};

#define STATIC
class Logger : public ILogger {
public:
	STATIC void set_level(LogLevel level);
    STATIC void log(LogLevel level, const std::string& msg);
	STATIC LogLevel get_level();
    STATIC void verbose(const std::string& msg) { log(LogLevel::VERBOSE, msg);}
    STATIC void debug(const std::string& msg) { log(LogLevel::DEBUG, msg);}
    STATIC void info(const std::string& msg) { log(LogLevel::INFO, msg);}
    STATIC void warn(const std::string& msg) { log(LogLevel::WARN, msg);}
    STATIC void error(const std::string& msg) { log(LogLevel::ERROR, msg);}
    STATIC void event(const std::string& msg) { log(LogLevel::EVENT, msg);}
    /* A data point, "<kind> key=value ...", for the event sink only and
       never written to the log: values too frequent for the journal,
       e.g. the power at each meter impulse. */
    void point(const std::string& msg);
    /* Gets every event line (logged true), whatever the log level
       shows, and every point (logged false); set once at the start.
       Called on the thread that logs, maybe under a device lock: it
       must only queue the line. */
    using EventSink = std::function<void(const std::string& line, bool logged)>;
    void set_event_sink(EventSink sink);
    /* " key=value" for an event line; the value in double quotes when
       it is empty or has a blank, a quote or a '=' (a quote in it as
       \") */
    static std::string kv(const std::string& key, const std::string& val);

	/* Every warning and error since the start, whatever the log level
	   shows, and the last one of each with the time it happened - for
	   status/health. */
	struct Recent {
		uint64_t count = 0;
		std::string last;	// "" when there was none yet
		std::chrono::system_clock::time_point when;
	};
	Recent warnings() const;
	Recent errors() const;

private:
    LogLevel _level = LogLevel::INFO;
    STATIC std::string levelToString(LogLevel level);
	mutable std::mutex recent_mtx;
	// one line at a time: threads (FUSE, poll, plugins) log at once
	std::mutex out_mtx;
#ifdef TESTING
	// the labels are only written to a terminal, which a test run's
	// output need not be
	TEST_FRIENDS_LOGGER
#endif
	Recent recent_warn, recent_err;
	std::mutex sink_mtx;
	EventSink sink;
	void to_sink(const std::string& msg, bool logged);
};

#endif
