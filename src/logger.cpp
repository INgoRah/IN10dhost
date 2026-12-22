#include <algorithm>
#include <iostream>
#include <string>
#include <unistd.h> // for isatty
#include "logger.h"

void Logger::set_level(LogLevel level) {
	_level = level;
}

LogLevel Logger::get_level() {
	return _level;
}

#ifndef NO_TERM
std::string Logger::levelToString(LogLevel level) {
	switch (level) {
		case LogLevel::DEBUG: return "DEBUG";
		case LogLevel::VERBOSE: return "VERBOSE";
		case LogLevel::INFO:  return "INFO";
		case LogLevel::EVENT: return "EVENT";
		case LogLevel::WARN:  return "WARN";
		case LogLevel::ERROR: return "ERROR";
		default: return "UNKNOWN";
	}
}
#endif

std::string Logger::kv(const std::string& key, const std::string& val)
{
	bool quote = val.empty() ||
		val.find_first_of(" \t\"=") != std::string::npos;
	std::string s = " " + key + "=";

	if (!quote)
		return s + val;
	s += '"';
	for (char c : val) {
		if (c == '"')
			s += '\\';
		s += c;
	}
	return s + '"';
}

void Logger::set_event_sink(EventSink s)
{
	std::lock_guard<std::mutex> lk(sink_mtx);
	sink = std::move(s);
}

void Logger::to_sink(const std::string& msg, bool logged)
{
	EventSink s;
	{
		std::lock_guard<std::mutex> lk(sink_mtx);
		s = sink;
	}
	if (s)
		s(msg, logged);
}

void Logger::point(const std::string& msg)
{
	to_sink(msg, false);
}

Logger::Recent Logger::warnings() const
{
	std::lock_guard<std::mutex> lk(recent_mtx);
	return recent_warn;
}

Logger::Recent Logger::errors() const
{
	std::lock_guard<std::mutex> lk(recent_mtx);
	return recent_err;
}

void Logger::log(LogLevel level, const std::string& msg) {
#ifndef NO_TERM
	bool is_terminal = isatty(STDOUT_FILENO);
#endif
	if (level == LogLevel::WARN || level == LogLevel::ERROR) {
		// counted even when the level does not show them
		std::lock_guard<std::mutex> lk(recent_mtx);
		Recent& r = level == LogLevel::WARN ? recent_warn : recent_err;
		r.count++;
		r.last = msg;
		r.when = std::chrono::system_clock::now();
	}
	// the plugins get every event, also when the level hides them
	if (level == LogLevel::EVENT)
		to_sink(msg, true);
	if (_level < level) {
		return; // Skip messages below the current log level
	}
	std::string line;
#ifndef NO_TERM
	if (is_terminal) {
		// Foreground: Pretty-print with labels
		line = "[" + std::string(levelToString(level)) + "] " + msg + "\n";
	} else {
#endif
		// Background: Use systemd journal prefixes
		// systemd parses "<N>" at the start of a line as priority N,
		// 0..7 only: VERBOSE (8) is logged as debug (7), an "<8>"
		// would end up in the message text at the default priority
		line = "<" + std::to_string(std::min(static_cast<int>(level), 7)) + ">" + msg + "\n";
#ifndef NO_TERM
	}
#endif
	// the whole line in one go: pieces of lines of other threads
	// in between end up in the journal as "<<7>7.x ...>y ..."
	std::lock_guard<std::mutex> lk(out_mtx);
	std::cout << line << std::flush;
}

