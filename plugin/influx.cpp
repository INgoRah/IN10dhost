/*
 * influx - writes the event lines and data points of in10dfs to an
 * InfluxDB 1.x (or anything taking its line protocol, e.g.
 * VictoriaMetrics), for graphs and dashboards (Grafana).
 *
 * The source is ACT_EVENT: every event line ("temp dev=Büro val=20.5",
 * "output role=light ... on=1", "heating room=... target=21.10") and
 * every data point that is not logged ("meter dev=control w=230
 * total=8681020" at each impulse). Each becomes one line of the line
 * protocol, with the time it happened:
 *
 *   <kind>,<tags> <fields> <ms>
 *
 * The keys in "tags" (room, dev, name, role, pin, ...) are tags; any
 * other value is a field: a number as a number, anything else as a
 * string. A line without any field gets n=1, so it can be counted.
 *
 * The lines are sent in batches every "interval" seconds, POST
 * <url>/write?db=<db>&precision=ms. While the database cannot be
 * reached they are kept, up to "max_buffer", the oldest dropped beyond.
 * A missing database is created (CREATE DATABASE) once.
 *
 * Config (plugins/influx in in10d.json):
 *   url         http://localhost:8086
 *   db          in10d
 *   user, password   for an InfluxDB with authentication, else empty
 *   interval    10 s between two writes
 *   max_buffer  20000 lines kept at most while it cannot write
 *   kinds       ["meter", "power", "temp", "load", "loads"]: only these
 *               kinds, the power (each impulse, hour and day), the
 *               temperatures and the devices of loads.js; [] all
 *   skip        [] kinds left out, e.g. ["input"]
 *   points      true: the data points too (meter), not only events
 *   tags        the keys written as tags
 *
 * Files: status/influx, what was sent, what waits, the last error.
 *
 * Nothing here may throw: the daemon links its own copy of the C++
 * runtime, an exception raised in a plugin cannot be unwound and aborts.
 * json values are checked before they are read.
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <format>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <curl/curl.h>
#include "plugin.h"

namespace {

constexpr const char* STATUS_FILE = "status/influx";
// lines per request at most
constexpr size_t BATCH = 5000;
constexpr int BACKOFF_MAX_S = 300;

const std::vector<std::string> DEFAULT_KINDS = { "meter", "power", "temp", "load", "loads" };
const std::vector<std::string> DEFAULT_TAGS = {
	"room", "dev", "name", "role", "pin", "rom", "reason", "via", "by",
	"why", "user", "device", "press", "shadow", "phase",
};

using KV = std::vector<std::pair<std::string, std::string>>;

/* "kind k=v k=\"a b\" ..." as Logger::kv() writes it; false without a
   kind */
bool parse_event(const std::string& line, std::string& kind, KV& kv)
{
	size_t i = line.find(' ');
	kind = line.substr(0, i);
	if (kind.empty())
		return false;
	while (i != std::string::npos && i < line.size()) {
		while (i < line.size() && line[i] == ' ')
			i++;
		if (i >= line.size())
			break;
		size_t eq = line.find('=', i);
		size_t sp = line.find(' ', i);
		// a word without '=': not a key=value, skipped
		if (eq == std::string::npos || (sp != std::string::npos && sp < eq)) {
			i = sp;
			continue;
		}
		std::string key = line.substr(i, eq - i);
		std::string val;
		i = eq + 1;
		if (i < line.size() && line[i] == '"') {
			for (i++; i < line.size() && line[i] != '"'; i++) {
				if (line[i] == '\\' && i + 1 < line.size())
					i++;
				val += line[i];
			}
			if (i < line.size())
				i++;	// the closing quote
		} else {
			size_t e = line.find(' ', i);
			val = line.substr(i, e == std::string::npos ? std::string::npos : e - i);
			i = e;
		}
		if (!key.empty())
			kv.emplace_back(std::move(key), std::move(val));
	}
	return true;
}

/* a measurement: ',' and ' ' escaped */
std::string esc_meas(const std::string& s)
{
	std::string r;
	for (char c : s) {
		if (c == ',' || c == ' ')
			r += '\\';
		r += c;
	}
	return r;
}

/* a tag key or value, a field key: ',', '=' and ' ' escaped */
std::string esc_key(const std::string& s)
{
	std::string r;
	for (char c : s) {
		if (c == ',' || c == '=' || c == ' ')
			r += '\\';
		if (c == '\n' || c == '\r')
			c = ' ';
		r += c;
	}
	return r;
}

/* a string field: in quotes, '"' and '\' escaped */
std::string esc_str(const std::string& s)
{
	std::string r = "\"";
	for (char c : s) {
		if (c == '"' || c == '\\')
			r += '\\';
		if (c == '\n' || c == '\r')
			c = ' ';
		r += c;
	}
	return r + "\"";
}

bool is_number(const std::string& s)
{
	if (s.empty() || std::isspace((unsigned char)s[0]))
		return false;
	// no hex, inf or nan
	for (char c : s)
		if (!std::strchr("0123456789+-.eE", c))
			return false;
	char* end = nullptr;
	double d = std::strtod(s.c_str(), &end);
	return end && *end == '\0' && std::isfinite(d);
}

/* one line of the line protocol, "" for an event that is not one */
std::string influx_line(const std::string& event, int64_t ts_ms, const std::set<std::string>& tags)
{
	std::string kind;
	KV kv;
	if (!parse_event(event, kind, kv))
		return "";
	std::string t, f;
	for (const auto& [k, v] : kv) {
		if (tags.count(k)) {
			// an empty tag is no tag
			if (!v.empty())
				t += "," + esc_key(k) + "=" + esc_key(v);
		} else if (v.empty() || v == "-") {
			// "-" is no value (e.g. reached=- of heating): left out, a
			// string would make the field a string field for good
			continue;
		} else {
			f += (f.empty() ? "" : ",") + esc_key(k) + "=" + (is_number(v) ? v : esc_str(v));
		}
	}
	if (f.empty())
		f = "n=1";
	return esc_meas(kind) + t + " " + f + " " + std::to_string(ts_ms);
}

}	// namespace

class Influx : public Plugin {
private:
	ILogger* logger = nullptr;

	/* the settings, guarded by mtx */
	std::string url = "http://localhost:8086";
	std::string db = "in10d";
	std::string user, password;
	int interval = 10;
	size_t max_buffer = 20000;
	std::set<std::string> kinds{ DEFAULT_KINDS.begin(), DEFAULT_KINDS.end() };
	std::set<std::string> skip, tags{ DEFAULT_TAGS.begin(), DEFAULT_TAGS.end() };
	bool points = true;

	mutable std::mutex mtx;
	std::condition_variable cv;
	std::deque<std::string> buffer;
	std::thread worker;
	std::atomic<bool> stop{false};
	bool curl_ready = false;
	uint64_t sent = 0, dropped = 0, failures = 0;
	std::string last_error;
	std::time_t last_ok = 0;
	bool created = false;

	static size_t collect(char* p, size_t size, size_t nmemb, void* out)
	{
		std::string* s = (std::string*)out;
		if (s->size() < 4096)
			s->append(p, size * nmemb);
		return size * nmemb;
	}

	/* a POST, the HTTP status or 0 with err */
	long post(const std::string& to, const std::string& body, const std::string& u,
		const std::string& pw, std::string& answer, std::string& err)
	{
		CURL* c = curl_easy_init();
		if (!c) {
			err = "curl_easy_init failed";
			return 0;
		}
		char errbuf[CURL_ERROR_SIZE] = {};
		// the first option that fails stops it, as a failed perform does
		CURLcode rc = CURLE_OK;
		auto set = [&](CURLoption opt, auto val) {
			CURLcode r = curl_easy_setopt(c, opt, val);
			if (rc == CURLE_OK)
				rc = r;
		};
		set(CURLOPT_URL, to.c_str());
		set(CURLOPT_POST, 1L);
		set(CURLOPT_POSTFIELDS, body.c_str());
		set(CURLOPT_POSTFIELDSIZE, (long)body.size());
		set(CURLOPT_CONNECTTIMEOUT, 5L);
		set(CURLOPT_TIMEOUT, 20L);
		set(CURLOPT_NOSIGNAL, 1L);
		set(CURLOPT_PROTOCOLS_STR, "http,https");
		set(CURLOPT_WRITEFUNCTION, collect);
		set(CURLOPT_WRITEDATA, &answer);
		set(CURLOPT_ERRORBUFFER, errbuf);
		if (!u.empty()) {
			set(CURLOPT_USERNAME, u.c_str());
			set(CURLOPT_PASSWORD, pw.c_str());
		}
		long code = 0;
		if (rc == CURLE_OK)
			rc = curl_easy_perform(c);
		if (rc == CURLE_OK)
			rc = curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
		if (rc != CURLE_OK) {
			code = 0;
			err = errbuf[0] ? errbuf : curl_easy_strerror(rc);
		}
		curl_easy_cleanup(c);
		return code;
	}

	std::string escape_url(const std::string& s)
	{
		std::string r;
		for (unsigned char c : s) {
			if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
				r += (char)c;
			else
				r += std::format("%{:02X}", c);
		}
		return r;
	}

	/* writes up to BATCH lines; true when they were taken */
	bool write_batch()
	{
		std::string to, base, d, u, pw, body;
		size_t n;
		bool made;
		{
			std::lock_guard<std::mutex> lk(mtx);
			if (buffer.empty())
				return true;
			base = url;
			while (!base.empty() && base.back() == '/')
				base.pop_back();
			d = db;
			u = user;
			pw = password;
			made = created;
			n = std::min(buffer.size(), BATCH);
			for (size_t i = 0; i < n; i++)
				body += buffer[i] + "\n";
		}
		to = base + "/write?db=" + escape_url(d) + "&precision=ms";
		std::string answer, err;
		long code = post(to, body, u, pw, answer, err);
		// a database that is not there yet: made once, then again
		if (code == 404 && answer.find("database not found") != std::string::npos && !made) {
			std::string a2, e2;
			std::string q = "q=" + escape_url("CREATE DATABASE \"" + d + "\"");
			long c2 = post(base + "/query", q, u, pw, a2, e2);
			std::lock_guard<std::mutex> lk(mtx);
			created = true;
			if (c2 == 200) {
				if (logger)
					logger->info(std::format("influx: database {} created", d));
				return false;	// written with the next round
			}
		}
		std::lock_guard<std::mutex> lk(mtx);
		if (code == 204 || code == 200) {
			// what came meanwhile stays behind them
			n = std::min(n, buffer.size());
			buffer.erase(buffer.begin(), buffer.begin() + (long)n);
			sent += n;
			last_ok = std::time(nullptr);
			if (!last_error.empty() && logger)
				logger->info("influx: writing again");
			last_error.clear();
			failures = 0;
			return true;
		}
		std::string e = code ? std::format("HTTP {}", code) : std::move(err);
		if (code && !answer.empty())
			e += ": " + answer.substr(0, 200);
		while (!e.empty() && (e.back() == '\n' || e.back() == '\r'))
			e.pop_back();
		// a 400 is a bad line: kept, it would block the rest for good
		if (code == 400) {
			n = std::min(n, buffer.size());
			buffer.erase(buffer.begin(), buffer.begin() + (long)n);
			dropped += n;
		}
		if (e != last_error && logger)
			logger->warn("influx: " + e);
		last_error = std::move(e);
		failures++;
		return false;
	}

	void run()
	{
		for (;;) {
			int wait;
			{
				std::unique_lock<std::mutex> lk(mtx);
				// longer between tries while it fails, up to 5 minutes
				wait = (int)std::min<uint64_t>((uint64_t)interval << std::min<uint64_t>(failures, 5), BACKOFF_MAX_S);
				cv.wait_for(lk, std::chrono::seconds(std::max(wait, 1)), [this] { return stop.load(); });
				if (stop)
					return;
			}
			// all of it, batch by batch, as long as it works
			while (!stop && write_batch()) {
				std::lock_guard<std::mutex> lk(mtx);
				if (buffer.empty())
					break;
			}
		}
	}

	static std::set<std::string> str_set(const json& j)
	{
		std::set<std::string> s;
		if (j.is_array())
			for (const auto& v : j)
				if (v.is_string())
					s.insert(v.get<std::string>());
		return s;
	}

public:
	void info() override {}

	void init(ILogger* logger, IDevices*) override
	{
		this->logger = logger;
		if (curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK)
			curl_ready = true;
		else
			logger->error("influx: curl_global_init failed");
		if (files)
			files->file_add(this, STATUS_FILE, 1024);
		stop = false;
		worker = std::thread([this] { run(); });
	}

	void exit() override
	{
		{
			std::lock_guard<std::mutex> lk(mtx);
			stop = true;
		}
		cv.notify_all();
		if (worker.joinable())
			worker.join();
		// a last try for what is left, short
		if (curl_ready)
			write_batch();
		if (files)
			files->file_remove(this, STATUS_FILE);
		if (curl_ready)
			curl_global_cleanup();
		curl_ready = false;
		logger = nullptr;
	}

	json options_schema() const override
	{
		return json{
			{ "url", { { "default", "http://localhost:8086" }, { "type", "string" },
				{ "doc", "the InfluxDB (1.x API)" } } },
			{ "db", { { "default", "in10d" }, { "type", "string" }, { "doc", "the database, made when missing" } } },
			{ "user", { { "default", "" }, { "type", "string" }, { "doc", "with authentication only" } } },
			{ "password", { { "default", "" }, { "type", "string" }, { "secret", true },
				{ "doc", "with authentication only" } } },
			{ "interval", { { "default", 10 }, { "type", "number" }, { "min", 1 }, { "max", 300 },
				{ "unit", "s" }, { "doc", "between two writes" } } },
			{ "max_buffer", { { "default", 20000 }, { "type", "number" }, { "min", 100 }, { "max", 1000000 },
				{ "doc", "lines kept while it cannot write, older ones are dropped" } } },
			{ "kinds", { { "default", DEFAULT_KINDS }, { "type", "json" },
				{ "doc", "only these kinds (meter, power: the power; temp; load, loads: loads.js), e.g. add \"heating\", \"output\"; all when empty" } } },
			{ "skip", { { "default", json::array() }, { "type", "json" },
				{ "doc", "kinds left out, e.g. [\"input\"]" } } },
			{ "points", { { "default", true }, { "type", "bool" },
				{ "doc", "the data points too (meter: the power at each impulse)" } } },
			{ "tags", { { "default", DEFAULT_TAGS }, { "type", "json" },
				{ "doc", "the keys written as tags, the others are fields" } } },
		};
	}

	json config_get() const override
	{
		std::lock_guard<std::mutex> lk(mtx);
		json j;
		j["url"] = url;
		j["db"] = db;
		j["user"] = user;
		j["password"] = password;
		j["interval"] = interval;
		j["max_buffer"] = max_buffer;
		j["kinds"] = kinds;
		j["skip"] = skip;
		j["points"] = points;
		if (tags != std::set<std::string>(DEFAULT_TAGS.begin(), DEFAULT_TAGS.end()))
			j["tags"] = tags;
		return j;
	}

	void config_set(const json& j) override
	{
		std::lock_guard<std::mutex> lk(mtx);
		if (!j.is_object())
			return;
		auto str = [&j](const char* k, std::string& v) {
			if (j.contains(k) && j[k].is_string())
				v = j[k].get<std::string>();
		};
		str("url", url);
		str("db", db);
		str("user", user);
		str("password", password);
		if (j.contains("interval") && j["interval"].is_number())
			interval = std::clamp((int)j["interval"].get<double>(), 1, 300);
		if (j.contains("max_buffer") && j["max_buffer"].is_number())
			max_buffer = (size_t)std::clamp(j["max_buffer"].get<double>(), 100.0, 1000000.0);
		if (j.contains("kinds"))
			kinds = str_set(j["kinds"]);
		if (j.contains("skip"))
			skip = str_set(j["skip"]);
		if (j.contains("points") && j["points"].is_boolean())
			points = j["points"].get<bool>();
		if (j.contains("tags") && j["tags"].is_array())
			tags = str_set(j["tags"]);
		created = false;
	}

	int action(const ActionEvent& ev) override
	{
		if (ev.code != ACT_EVENT || !ev.data || !ev.data->is_object())
			return 0;
		const json& d = *ev.data;
		if (!d.contains("line") || !d["line"].is_string() || !d.contains("ts") || !d["ts"].is_number())
			return 0;
		const std::string& line = d["line"].get_ref<const std::string&>();
		bool logged = !d.contains("logged") || !d["logged"].is_boolean() || d["logged"].get<bool>();
		std::string kind = line.substr(0, line.find(' '));
		std::lock_guard<std::mutex> lk(mtx);
		if ((!logged && !points) || skip.count(kind) || (!kinds.empty() && !kinds.count(kind)))
			return 0;
		std::string l = influx_line(line, (int64_t)d["ts"].get<double>(), tags);
		if (l.empty())
			return 0;
		if (buffer.size() >= max_buffer) {
			buffer.pop_front();
			dropped++;
		}
		buffer.push_back(std::move(l));
		return 0;
	}

	int fs_read(const string& path, char* buf, size_t size) override
	{
		if (path != STATUS_FILE)
			return -ENOENT;
		std::string s;
		{
			std::lock_guard<std::mutex> lk(mtx);
			s = std::format("url {} db {}\nsent {} waiting {} dropped {}\n", url, db, sent, buffer.size(), dropped);
			if (last_ok) {
				char t[16];
				std::tm tm;
				localtime_r(&last_ok, &tm);
				std::strftime(t, sizeof(t), "%H:%M:%S", &tm);
				s += std::string("last write ") + t + "\n";
			}
			if (!last_error.empty())
				s += "error: " + last_error + "\n";
		}
		if (s.size() > size)
			s.resize(size);
		std::memcpy(buf, s.data(), s.size());
		return (int)s.size();
	}
};

extern "C" Plugin* create_plugin() {
	return new Influx();
}

extern "C" void destroy_plugin(Plugin* p) {
	delete p;
}
