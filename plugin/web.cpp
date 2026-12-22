/*
 * A small web page for the house: every room with its lights, heating
 * and other outputs to switch, its inputs and its temperatures. Built
 * from the roles and rooms of the pins and the rooms of the sensors as
 * they are now, nothing is generated: a room or role set later shows up
 * on the next update.
 *
 * No library: a plain HTTP/1.1 server on one thread of its own, one
 * request per connection, enough for a handful of browsers at home.
 *
 *   GET  /                 the page, files from "root"
 *   GET  /api/state        rooms, outputs, inputs, temperatures and humidity,
 *                          the power meters, the weather when weather.js
 *                          runs (status/weather), the heating when
 *                          heating.js runs (heating/state)
 *   GET  /api/events       the same as server-sent events, on every change
 *   POST /api/pin          {"rom": "29.0701F8FE6677F4", "pin": 2, "on": true},
 *                          a PWM output also {"rom", "pin", "level": 0..100}
 *   POST /api/role         {"role": "light", "on": false}
 *   POST /api/file         {"path": "fritzbox/wlan", "value": false}, the
 *                          switch of a panel (below), nothing else;
 *                          {"path": "heating/buero/boost", "value": "60"},
 *                          text for a file named in the "controls" of
 *                          heating/state, below heating/ only
 *   GET  /api/settings     every setting of the daemon and the plugins:
 *                          [{"name", "schema", "options"}], see
 *                          Plugin::options_schema(); secrets masked,
 *                          "errors" of the last writes
 *   POST /api/settings     {"plugin": "jsengine", "path": ["heating",
 *                          "options", "early_off"], "value": "0.3"}, as
 *                          if written to its file below settings/; only
 *                          with "settings": "rw" (default), never a
 *                          setting marked "web": false
 *   GET  /api/logs         {"reports": ["2026-12-10", ...], newest first}
 *   GET  /api/logs/report[/<YYYY-MM-DD>]
 *                          a daily report as text, the newest by default
 *   GET  /api/logs/journal/yesterday, .../today
 *                          the system journal of that day as text, at
 *                          most the last LOG_MAX bytes
 *
 * The logs are plain text so they can be fetched with curl as well,
 * e.g. to have them read by a tool. The daily reports are the files
 * <reports>/<date>.txt that daily-report.py writes.
 *
 * Panels: any plugin or script can put cards on the page (the "Devices"
 * tab) with a file below web/, e.g. web/fritzbox, that reads as a card
 * or a list of them:
 *
 *   { "title": "Network", "order": 10,
 *     "rows": [ { "label": "WLAN", "on": true, "switch": "fritzbox/wlan" },
 *               { "label": "anna", "value": "home since 18:05", "on": true },
 *               { "label": "Internet", "value": "12.3 Mbit/s" } ] }
 *
 * A row has a label, a value (text) and optionally "on": true/false (a
 * dot, green or grey) and "switch": a file of a plugin, the row is a
 * switch then and writes "1" or "0" to it. The cards are read every
 * PANEL_S seconds, and right after a switch.
 *
 * Config (plugins/web in in10d.json), all optional:
 *   port  8080
 *   bind  "" for every address, or one, e.g. "127.0.0.1"
 *   root  "/usr/share/in10dfs/web"
 *   auth  "user:password" for HTTP basic auth, "" for none
 *   cert  a PEM certificate (chain) file: HTTPS instead of HTTP
 *   key   its PEM private key file
 *   http_port  with HTTPS: a plain HTTP port as well, 0 for none. It
 *         serves only the CA certificate (ca) and a page to install it,
 *         everything else is sent on to HTTPS.
 *   ca    the CA certificate a phone needs to trust cert, see
 *         web-cert.sh
 *   logs  false: no /api/logs (the journal shows everything the
 *         system logs, to anyone who may open the page)
 *   reports  "/opt/lib/in10dfs/reports", where the daily reports are
 *   journalctl  "journalctl", the program that reads the journal
 *   influx  "http://localhost:8086", the InfluxDB (1.x) the sparklines
 *         of the last 24 h come from (see the influx plugin), "" none
 *   influx_db  "in10d", its database
 *
 * Anyone who reaches the port can switch: keep it in the LAN, set auth.
 * With cert and key the port speaks HTTPS only (OpenSSL, when built
 * with it); a renewed certificate is taken on the next config apply,
 * e.g. a touch of settings/plugins/web.
 *
 * Nothing here may throw: the daemon links its own copy of the C++
 * runtime (-static-libgcc/-static-libstdc++), an exception raised in a
 * plugin cannot be unwound and aborts. json is parsed without
 * exceptions, its values are checked before they are read.
 */
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <csignal>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef WEB_TLS
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#else
typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;
#endif
#include "plugin.h"
#include "interface/ds2408.h"

namespace {

// a request larger than this is refused, the page only sends small ones
constexpr size_t MAX_REQUEST = 16 * 1024;
// how long a client may take to send its request
constexpr int RECV_TIMEOUT_S = 2;
// the state is built again at least this often for the event clients:
// temperatures come without a change event
constexpr int REFRESH_S = 10;
// a comment line to the event clients, so proxies keep them open
constexpr int PING_S = 25;
// the panels of web/ files: how often they are read, the most of one
constexpr int PANEL_S = 2;
constexpr size_t PANEL_MAX = 16384;
// heating/state of heating.js, read every HEAT_S seconds
constexpr int HEAT_S = 5;
// the settings of all, read every SETTINGS_S seconds and after a write
constexpr int SETTINGS_S = 10;
// the longest text a control may write
constexpr size_t CONTROL_MAX = 32;
constexpr size_t MAX_EVENT_CLIENTS = 16;
// a log is cut to its last part beyond this
constexpr size_t LOG_MAX = 4 * 1024 * 1024;
// journalctl is stopped after this; the server waits meanwhile
constexpr int JOURNAL_S = 15;

std::string base64(const std::string& in)
{
	static const char tbl[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	size_t i = 0;

	for (; i + 2 < in.size(); i += 3) {
		uint32_t v = (uint8_t)in[i] << 16 | (uint8_t)in[i + 1] << 8 | (uint8_t)in[i + 2];
		out += tbl[v >> 18 & 63];
		out += tbl[v >> 12 & 63];
		out += tbl[v >> 6 & 63];
		out += tbl[v & 63];
	}
	if (i + 1 == in.size()) {
		uint32_t v = (uint8_t)in[i] << 16;
		out += tbl[v >> 18 & 63];
		out += tbl[v >> 12 & 63];
		out += "==";
	} else if (i + 2 == in.size()) {
		uint32_t v = (uint8_t)in[i] << 16 | (uint8_t)in[i + 1] << 8;
		out += tbl[v >> 18 & 63];
		out += tbl[v >> 12 & 63];
		out += tbl[v >> 6 & 63];
		out += '=';
	}
	return out;
}

uint64_t rom_to_code(std::string s)
{
	size_t dot = s.find('.');

	if (dot != std::string::npos)
		s.erase(dot, 1);
	return std::strtoull(s.c_str(), nullptr, 16);
}

const char* content_type(const std::filesystem::path& p)
{
	static const std::map<std::string, const char*> types = {
		{ ".html", "text/html; charset=utf-8" },
		{ ".css", "text/css; charset=utf-8" },
		{ ".js", "text/javascript; charset=utf-8" },
		{ ".json", "application/json" },
		{ ".webmanifest", "application/manifest+json" },
		{ ".svg", "image/svg+xml" },
		{ ".png", "image/png" },
		{ ".ico", "image/x-icon" },
	};
	auto it = types.find(p.extension().string());

	return it == types.end() ? "application/octet-stream" : it->second;
}

bool is_output_role(PinRole r)
{
	return r == PinRole::light || r == PinRole::socket || r == PinRole::fan ||
		r == PinRole::heating || r == PinRole::blind;
}

// a client connection, over TLS when ssl is set
struct Conn {
	int fd = -1;
	SSL* ssl = nullptr;
};

// at most n bytes, 0 when the client closed, < 0 on an error or timeout
ssize_t conn_recv(Conn& c, char* buf, size_t n)
{
#ifdef WEB_TLS
	if (c.ssl) {
		int r = SSL_read(c.ssl, buf, (int)n);
		return r > 0 ? r : (SSL_get_error(c.ssl, r) == SSL_ERROR_ZERO_RETURN ? 0 : -1);
	}
#endif
	for (;;) {
		ssize_t r = ::recv(c.fd, buf, n, 0);
		if (r < 0 && errno == EINTR)
			continue;
		return r;
	}
}

// sends all of it, false when the client is gone
bool send_all(Conn& c, const std::string& s)
{
	size_t done = 0;

	while (done < s.size()) {
		ssize_t n;
#ifdef WEB_TLS
		if (c.ssl) {
			// without SSL_MODE_ENABLE_PARTIAL_WRITE all of it or nothing
			int r = SSL_write(c.ssl, s.data() + done, (int)(s.size() - done));
			n = r > 0 ? r : -1;
		} else
#endif
			n = ::send(c.fd, s.data() + done, s.size() - done, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR && !c.ssl)
			continue;
		if (n <= 0)
			return false;
		done += (size_t)n;
	}
	return true;
}

void conn_close(Conn& c)
{
#ifdef WEB_TLS
	if (c.ssl) {
		SSL_shutdown(c.ssl);
		SSL_free(c.ssl);
		c.ssl = nullptr;
	}
#endif
	if (c.fd >= 0) {
		::shutdown(c.fd, SHUT_WR);
		::close(c.fd);
		c.fd = -1;
	}
}

/* --- a small HTTP client, for the InfluxDB on the board --- */

// host and port of "http://host[:port]"; false for anything else
bool http_url(const std::string& url, std::string& host, std::string& port)
{
	const std::string pre = "http://";
	if (url.rfind(pre, 0) != 0)
		return false;
	std::string hp = url.substr(pre.size());
	while (!hp.empty() && hp.back() == '/')
		hp.pop_back();
	if (hp.empty() || hp.find_first_of("/@[]?# ") != std::string::npos)
		return false;
	size_t c = hp.rfind(':');
	host = hp.substr(0, c);
	port = c == std::string::npos ? "80" : hp.substr(c + 1);
	if (host.empty() || port.empty() || port.size() > 5
		|| port.find_first_not_of("0123456789") != std::string::npos)
		return false;
	return true;
}

std::string url_encode(const std::string& s)
{
	std::string out;
	for (unsigned char ch : s) {
		if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~')
			out += (char)ch;
		else
			out += std::format("%{:02X}", ch);
	}
	return out;
}

// GET of target; the HTTP status, -1 when there was no answer
int http_get(const std::string& host, const std::string& port, const std::string& target,
	int timeout_ms, std::string& body)
{
	auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	auto left = [&] {
		auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
		return ms > 0 ? (int)ms : 0;
	};
	addrinfo hints{}, *res = nullptr;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res)
		return -1;
	int fd = -1;
	for (addrinfo* a = res; a && fd < 0; a = a->ai_next) {
		fd = ::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol);
		if (fd < 0)
			continue;
		int err = 0;
		socklen_t l = sizeof(err);
		pollfd p{ fd, POLLOUT, 0 };
		if ((::connect(fd, a->ai_addr, a->ai_addrlen) != 0 && errno != EINPROGRESS)
			|| ::poll(&p, 1, left()) != 1
			|| getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l) != 0 || err) {
			::close(fd);
			fd = -1;
		}
	}
	freeaddrinfo(res);
	if (fd < 0)
		return -1;
	std::string req = "GET " + target + " HTTP/1.0\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
	size_t sent = 0;
	while (sent < req.size()) {
		pollfd p{ fd, POLLOUT, 0 };
		if (::poll(&p, 1, left()) != 1)
			break;
		ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, MSG_NOSIGNAL);
		if (n <= 0)
			break;
		sent += (size_t)n;
	}
	std::string in;
	if (sent == req.size())
		for (;;) {
			pollfd p{ fd, POLLIN, 0 };
			if (::poll(&p, 1, left()) != 1)
				break;
			char buf[8192];
			ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
			if (n <= 0 || in.size() > 4 * 1024 * 1024)
				break;
			in.append(buf, (size_t)n);
		}
	::close(fd);
	size_t he = in.find("\r\n\r\n");
	if (in.rfind("HTTP/1.", 0) != 0 || in.size() < 12 || he == std::string::npos)
		return -1;
	body = in.substr(he + 4);
	return std::atoi(in.c_str() + 9);
}

struct Request {
	std::string method;
	std::string path;
	std::map<std::string, std::string> headers; // names in lower case
	std::string body;
};

struct Config {
	int port = 8080;
	std::string bind;
	std::string root = "/usr/share/in10dfs/web";
	std::string auth;
	std::string cert;
	std::string key;
	int http_port = 0;
	std::string ca;
	bool logs = true;
	std::string reports = "/opt/lib/in10dfs/reports";
	std::string journalctl = "journalctl";
	// the Settings tab: "rw", "ro" or "off"
	std::string settings = "rw";
	// the sparklines' InfluxDB, none when empty
	std::string influx = "http://localhost:8086";
	std::string influx_db = "in10d";

	bool operator==(const Config&) const = default;
};

} // namespace

class Web : public Plugin {
private:
	ILogger* logger = nullptr;
	IDevices* devices = nullptr;

	mutable std::mutex mtx; // cfg
	Config cfg;

	std::thread worker;
	std::atomic<bool> stop{false};
	// something changed, the event clients get the state soon
	std::atomic<bool> dirty{true};
	int listen_fd = -1;
	// the plain HTTP port next to HTTPS, see Config::http_port
	int plain_fd = -1;
	SSL_CTX* ctx = nullptr;
	// when the certificate was written, to take a renewed one
	std::filesystem::file_time_type cert_time{};
	// written to wake the worker, see stop_server()
	int wake[2] = { -1, -1 };
	std::vector<Conn> event_clients;
	// the last /api/history answer, asked again after HISTORY_CACHE_S
	std::string hist_body, hist_key;
	std::chrono::steady_clock::time_point hist_at{}, hist_fail_at{};
	std::string last_state;
	// the last good reading of each sensor: a poll in progress drops
	// temp_ok for a moment, the page must not blink
	std::map<std::string, float> last_temp;
	/* status/weather of weather.js, read in action() - never by the
	   worker, see IPluginFiles::file_read() - null without it */
	std::mutex wx_mtx;
	json weather;
	int wx_tick = 0;
	/* the panels of web/ files, read in action() as well, the files
	   their switches may write and the writes asked for, done in
	   action() too */
	json panels = json::array();
	std::set<std::string> switches;
	std::vector<std::pair<std::string, std::string>> writes;
	/* heating/state of heating.js, null without, and the files the page
	   may write text to */
	json heating;
	std::set<std::string> controls;
	/* the settings of all, masked, read in action(); the writes asked
	   for and what the last of each said, "<plugin>/<a>/<b>" -> error */
	json settings = json::array();
	struct SettingWrite {
		std::string plugin;
		std::vector<std::string> path;
		std::string value;
	};
	std::vector<SettingWrite> setting_writes;
	json setting_errors = json::object();

	/* --- the state --- */

	json build_state()
	{
		struct Room {
			json outputs = json::array();
			json inputs = json::array();
			json temps = json::array();
		};
		std::map<std::string, Room> rooms;

		for (const auto& p : devices->pins()) {
			// a button has no state worth showing, only its presses
			if (p.role == PinRole::button)
				continue;
			json o{
				{ "rom", p.rom },
				{ "pin", p.pin },
				{ "role", pin_role_str(p.role) },
				{ "name", p.name },
				{ "on", p.on },
			};
			if (p.pwm) {
				o["pwm"] = true;
				o["level"] = p.level;
			}
			if (p.output && is_output_role(p.role))
				rooms[p.room].outputs.push_back(std::move(o));
			else
				rooms[p.room].inputs.push_back(std::move(o));
		}
		for (const auto& t : devices->temps()) {
			json o{ { "rom", t.rom }, { "name", t.name }, { "stale", t.stale } };

			o["hum"] = t.hum >= 0 ? json(t.hum) : json(nullptr);
			o["window"] = t.window;

			if (t.ok)
				last_temp[t.rom] = t.temp;
			auto it = last_temp.find(t.rom);
			if (it != last_temp.end())
				o["temp"] = std::round(it->second * 10) / 10;
			else
				o["temp"] = nullptr;
			rooms[t.room].temps.push_back(std::move(o));
		}

		json out = json::array();
		// named rooms first, in order, the ones without a room last
		for (auto& [name, r] : rooms) {
			if (name.empty())
				continue;
			out.push_back({ { "name", name }, { "outputs", r.outputs },
				{ "inputs", r.inputs }, { "temps", r.temps } });
		}
		if (rooms.count("")) {
			auto& r = rooms[""];
			out.push_back({ { "name", "" }, { "outputs", r.outputs },
				{ "inputs", r.inputs }, { "temps", r.temps } });
		}
		json meters = json::array();
		for (const auto& m : devices->meters())
			meters.push_back({ { "rom", m.rom }, { "name", m.name },
				{ "power", m.seen ? json(m.power) : json(nullptr) }, { "total", m.total },
				{ "today", m.today >= 0 ? json(m.today) : json(nullptr) }, { "today_partial", m.today_partial },
				{ "yesterday", m.yesterday >= 0 ? json(m.yesterday) : json(nullptr) },
				{ "yesterday_partial", m.yesterday_partial } });

		json state{ { "rooms", out }, { "meters", meters } };
		std::lock_guard<std::mutex> lk(wx_mtx);
		state["weather"] = weather;
		state["panels"] = panels;
		state["heating"] = heating;
		return state;
	}

	/* --- the sparklines: the last 24 h from InfluxDB --- */

	static constexpr int64_t HIST_STEP_MS = 30 * 60 * 1000;
	static constexpr int HIST_N = 48;
	static constexpr int HISTORY_CACHE_S = 300;

	/* {"from", "step", "power": [W per step], "temps": {"<sensor>": [°C]}},
	   null where nothing is known; the last step is the running one */
	std::string get_history(const Config& c)
	{
		if (c.influx.empty())
			return error(404, "Not Found");
		auto now = std::chrono::steady_clock::now();
		std::string key = c.influx + "\n" + c.influx_db;
		if (key == hist_key && !hist_body.empty() && now - hist_at < std::chrono::seconds(HISTORY_CACHE_S))
			return response(200, "OK", "application/json", hist_body);
		// not asked again for a minute after it failed: the page waits
		if (hist_fail_at != std::chrono::steady_clock::time_point{} && now - hist_fail_at < std::chrono::seconds(60))
			return error(502, "Bad Gateway");
		std::string host, port, body;
		if (!http_url(c.influx, host, port))
			return error(500, "Internal Server Error");
		// the energy between the last impulses of two steps, the mean
		// temperature per step and sensor
		const std::string q = "SELECT non_negative_difference(last(\"total\")) FROM \"meter\" "
			"WHERE time > now() - 1470m GROUP BY time(30m); "
			"SELECT mean(\"val\") FROM \"temp\" WHERE time > now() - 24h GROUP BY time(30m), \"dev\" fill(previous)";
		int st = http_get(host, port, "/query?db=" + url_encode(c.influx_db) + "&epoch=ms&q=" + url_encode(q),
			3000, body);
		json r = st == 200 ? json::parse(body, nullptr, false) : json();
		if (!r.is_object() || !r.contains("results") || !r["results"].is_array()) {
			logger->warn(std::format("web: no history from {}: {}", c.influx,
				st < 0 ? std::string("no answer") : std::format("HTTP {}", st)));
			hist_fail_at = now;
			return error(502, "Bad Gateway");
		}
		int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::system_clock::now().time_since_epoch()).count();
		int64_t from = now_ms / HIST_STEP_MS * HIST_STEP_MS - (HIST_N - 1) * HIST_STEP_MS;
		json power = json::array(), temps = json::object();
		for (int i = 0; i < HIST_N; i++)
			power.push_back(nullptr);
		auto slot = [&](const json& v) {
			if (!v.is_array() || v.size() < 2 || !v[0].is_number() || !v[1].is_number())
				return -1;
			int64_t t = v[0].get<int64_t>();
			if (t < from)
				return -1;
			int64_t i = (t - from) / HIST_STEP_MS;
			return i < HIST_N ? (int)i : -1;
		};
		for (const auto& res : r["results"]) {
			if (!res.is_object() || !res.contains("series") || !res["series"].is_array())
				continue;
			int sid = res.contains("statement_id") && res["statement_id"].is_number() ? res["statement_id"].get<int>() : -1;
			for (const auto& s : res["series"]) {
				if (!s.is_object() || !s.contains("values") || !s["values"].is_array())
					continue;
				if (sid == 0) {
					for (const auto& v : s["values"]) {
						int i = slot(v);
						if (i < 0)
							continue;
						double wh = v[1].get<double>();
						int64_t span = HIST_STEP_MS;
						// the running step: as long as it is yet
						if (i == HIST_N - 1)
							span = now_ms - v[0].get<int64_t>();
						if (span >= 5 * 60 * 1000)
							power[i] = std::lround(wh * 3600000.0 / (double)span);
					}
				} else if (sid == 1) {
					std::string dev;
					if (s.contains("tags") && s["tags"].is_object() && s["tags"].contains("dev")
						&& s["tags"]["dev"].is_string())
						dev = s["tags"]["dev"].get<std::string>();
					if (dev.empty())
						continue;
					json a = json::array();
					for (int i = 0; i < HIST_N; i++)
						a.push_back(nullptr);
					for (const auto& v : s["values"]) {
						int i = slot(v);
						if (i >= 0)
							a[i] = std::round(v[1].get<double>() * 10) / 10;
					}
					temps[std::move(dev)] = std::move(a);
				}
			}
		}
		hist_body = json{ { "from", from }, { "step", HIST_STEP_MS }, { "power", power }, { "temps", temps } }.dump();
		hist_key = std::move(key);
		hist_at = now;
		hist_fail_at = {};
		return response(200, "OK", "application/json", hist_body);
	}

	/* --- requests --- */

	static std::string response(int code, const char* reason, const std::string& type,
		const std::string& body, const std::string& extra = "")
	{
		return std::format("HTTP/1.1 {} {}\r\nContent-Type: {}\r\nContent-Length: {}\r\n"
			"Cache-Control: no-cache\r\nConnection: close\r\n{}\r\n{}",
			code, reason, type, body.size(), extra, body);
	}

	static std::string error(int code, const char* reason)
	{
		return response(code, reason, "text/plain; charset=utf-8", std::string(reason) + "\n");
	}

	static std::string json_reply(const json& j, int code = 200)
	{
		return code == 400 ? response(400, "Bad Request", "application/json", j.dump())
			: response(200, "OK", "application/json", j.dump());
	}

	// reads one request, false when there is none to answer
	static bool read_request(Conn& conn, Request& req)
	{
		std::string data;
		char buf[4096];
		size_t head_end;

		while ((head_end = data.find("\r\n\r\n")) == std::string::npos) {
			if (data.size() > MAX_REQUEST)
				return false;
			ssize_t n = conn_recv(conn, buf, sizeof(buf));
			if (n <= 0)
				return false;
			data.append(buf, (size_t)n);
		}

		std::istringstream head(data.substr(0, head_end));
		std::string line;
		std::string version;

		if (!std::getline(head, line))
			return false;
		std::istringstream first(line);
		first >> req.method >> req.path >> version;
		if (req.method.empty() || req.path.empty() || req.path[0] != '/')
			return false;
		while (std::getline(head, line)) {
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			size_t c = line.find(':');
			if (c == std::string::npos)
				continue;
			std::string k = line.substr(0, c);
			std::transform(k.begin(), k.end(), k.begin(), ::tolower);
			size_t v = line.find_first_not_of(' ', c + 1);
			req.headers[k] = v == std::string::npos ? "" : line.substr(v);
		}

		size_t len = 0;
		auto it = req.headers.find("content-length");
		if (it != req.headers.end())
			len = std::strtoul(it->second.c_str(), nullptr, 10);
		if (len > MAX_REQUEST)
			return false;
		req.body = data.substr(head_end + 4);
		while (req.body.size() < len) {
			ssize_t n = conn_recv(conn, buf, sizeof(buf));
			if (n <= 0)
				return false;
			req.body.append(buf, (size_t)n);
		}
		req.body.resize(len);
		// the query is of no use to any of the paths
		size_t q = req.path.find('?');
		if (q != std::string::npos)
			req.path.erase(q);
		return true;
	}

	std::string serve_file(const Config& c, const std::string& path)
	{
		std::string rel = path == "/" ? "index.html" : path.substr(1);

		if (rel.find("..") != std::string::npos)
			return error(403, "Forbidden");
		std::filesystem::path p = std::filesystem::path(c.root) / rel;
		std::error_code ec;
		if (!std::filesystem::is_regular_file(p, ec))
			return error(404, "Not Found");
		std::ifstream f(p, std::ios::binary);
		if (!f)
			return error(404, "Not Found");
		std::ostringstream ss;
		ss << f.rdbuf();
		return response(200, "OK", content_type(p), ss.str());
	}

	/* --- logs --- */

	static bool is_date(const std::string& d)
	{
		if (d.size() != 10 || d[4] != '-' || d[7] != '-')
			return false;
		for (size_t i : { 0, 1, 2, 3, 5, 6, 8, 9 })
			if (!std::isdigit((unsigned char)d[i]))
				return false;
		return true;
	}

	static std::string text_reply(const std::string& body)
	{
		return response(200, "OK", "text/plain; charset=utf-8", body);
	}

	// the dates of the reports there are, newest first
	static std::vector<std::string> report_dates(const Config& c)
	{
		std::vector<std::string> d;
		std::error_code ec;

		for (auto it = std::filesystem::directory_iterator(c.reports, ec);
		     !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
			const auto& p = it->path();
			if (p.extension() == ".txt" && is_date(p.stem().string()))
				d.push_back(p.stem().string());
		}
		std::sort(d.rbegin(), d.rend());
		return d;
	}

	// keeps the end of a log; a line cut in two is dropped
	static void keep_end(std::string& s, size_t max)
	{
		if (s.size() <= max)
			return;
		size_t cut = s.size() - max;
		size_t nl = s.find('\n', cut);
		cut = nl == std::string::npos ? cut : nl + 1;
		s = std::format("... (the first {} bytes are left out)\n", cut) + s.substr(cut);
	}

	// journalctl for one day; empty and err set when it did not run
	static std::string journal(const Config& c, const std::string& day, std::string& err)
	{
		std::vector<std::string> args = { c.journalctl, "--no-pager", "-o", "short-iso", "--since", day };
		if (day == "yesterday") {
			args.push_back("--until");
			args.push_back("today");
		}
		std::vector<char*> argv;
		for (auto& a : args)
			argv.push_back(a.data());
		argv.push_back(nullptr);

		int fds[2];
		if (pipe2(fds, O_CLOEXEC) != 0) {
			err = std::strerror(errno);
			return "";
		}
		posix_spawn_file_actions_t fa;
		posix_spawn_file_actions_init(&fa);
		posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
		posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
		pid_t pid;
		int rc = posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
		posix_spawn_file_actions_destroy(&fa);
		::close(fds[1]);
		if (rc != 0) {
			::close(fds[0]);
			err = std::format("{}: {}", c.journalctl, std::strerror(rc));
			return "";
		}
		std::string out;
		char buf[65536];
		auto end = std::chrono::steady_clock::now() + std::chrono::seconds(JOURNAL_S);
		bool timeout = false;
		for (;;) {
			auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
				end - std::chrono::steady_clock::now()).count();
			if (left <= 0) {
				timeout = true;
				break;
			}
			pollfd pf{ fds[0], POLLIN, 0 };
			if (poll(&pf, 1, (int)left) < 0 && errno != EINTR)
				break;
			ssize_t n = ::read(fds[0], buf, sizeof(buf));
			if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN))
				break;
			if (n > 0) {
				out.append(buf, (size_t)n);
				// only the end is kept, not all of a huge day
				if (out.size() > 2 * LOG_MAX)
					out.erase(0, out.size() - LOG_MAX);
			}
		}
		::close(fds[0]);
		if (timeout)
			kill(pid, SIGKILL);
		waitpid(pid, nullptr, 0);
		keep_end(out, LOG_MAX);
		if (timeout)
			out += std::format("... (stopped after {} s)\n", JOURNAL_S);
		return out;
	}

	std::string serve_log(const Config& c, const std::string& path)
	{
		if (path == "/api/logs") {
			json r = json::array();
			for (auto& d : report_dates(c))
				r.push_back(d);
			return json_reply(json{ { "reports", r }, { "journal", { "yesterday", "today" } } });
		}
		std::string rest = path.substr(std::strlen("/api/logs/"));
		if (rest == "report" || rest.rfind("report/", 0) == 0) {
			std::string date = rest.size() > 7 ? rest.substr(7) : "";
			if (date.empty()) {
				auto d = report_dates(c);
				if (d.empty())
					return error(404, "Not Found");
				date = d.front();
			}
			if (!is_date(date))
				return error(400, "Bad Request");
			std::ifstream f(std::filesystem::path(c.reports) / (date + ".txt"), std::ios::binary);
			if (!f)
				return error(404, "Not Found");
			std::ostringstream ss;
			ss << f.rdbuf();
			std::string t = ss.str();
			keep_end(t, LOG_MAX);
			return text_reply(t);
		}
		if (rest == "journal/today" || rest == "journal/yesterday") {
			std::string err;
			std::string t = journal(c, rest.substr(8), err);
			if (!err.empty()) {
				if (logger)
					logger->warn("web: journal: " + err);
				return response(503, "Service Unavailable", "text/plain; charset=utf-8", err + "\n");
			}
			return text_reply(t);
		}
		return error(404, "Not Found");
	}

	// the value of a member when it is there with that type
	static bool get(const json& j, const char* key, std::string& v)
	{
		auto it = j.find(key);
		if (it == j.end() || !it->is_string())
			return false;
		v = it->get<std::string>();
		return true;
	}
	static bool get(const json& j, const char* key, int& v)
	{
		auto it = j.find(key);
		if (it == j.end() || !it->is_number_integer())
			return false;
		v = it->get<int>();
		return true;
	}
	static bool get(const json& j, const char* key, bool& v)
	{
		auto it = j.find(key);
		if (it == j.end() || !it->is_boolean())
			return false;
		v = it->get<bool>();
		return true;
	}

	std::string set_pin(const json& j)
	{
		std::string rom;
		int pin = -1;
		bool on = false;
		int level = -1;

		// on/off, or for a PWM output a level instead
		bool by_level = get(j, "level", level);
		if (!get(j, "rom", rom) || !get(j, "pin", pin) || (!by_level && !get(j, "on", on)))
			return error(400, "Bad Request");
		if (by_level && (level < 0 || level > 100))
			return error(400, "Bad Request");

		for (const auto& p : devices->pins()) {
			if (p.rom != rom || p.pin != pin)
				continue;
			if (!p.output || !is_output_role(p.role))
				return error(403, "Forbidden");
			auto* d = dynamic_cast<IDS2408*>(devices->get_dev(rom_to_code(rom)));
			if (!d)
				return error(404, "Not Found");
			if (by_level) {
				if (!p.pwm)
					return error(400, "Bad Request");
				// coverity[sleep] - a bus transaction, on this thread only
				if (d->level_set((uint8_t)pin, (uint8_t)level) != 0xAA)
					return error(502, "Bad Gateway");
				logger->info(std::format("web: {}.{} level {}", rom, pin, level));
				dirty = true;
				return json_reply(json{ { "ok", true } });
			}
			// coverity[sleep] - a bus transaction, on this thread only
			if (d->pin_switch((uint8_t)pin, on ? ON : OFF) != 0)
				return error(502, "Bad Gateway");
			logger->info(std::format("web: {}.{} {}", rom, pin, on ? "on" : "off"));
			dirty = true;
			return json_reply(json{ { "ok", true } });
		}
		return error(404, "Not Found");
	}

	std::string set_role(const json& j)
	{
		std::string name;
		bool on = false;

		if (!get(j, "role", name) || !get(j, "on", on))
			return error(400, "Bad Request");
		auto role = pin_role_parse(std::move(name));
		if (!role || !is_output_role(*role))
			return error(400, "Bad Request");
		int failed = devices->role_switch(*role, on);
		logger->info(std::format("web: all {} {}", pin_role_str(*role), on ? "on" : "off"));
		dirty = true;
		return json_reply(json{ { "ok", failed == 0 }, { "failed", failed } });
	}

	bool authorized(const Config& c, const Request& req) const
	{
		/* what a browser fetches without credentials to install the
		   page as an app: nothing in there to protect */
		static const char* open[] = { "/manifest.webmanifest", "/icon.svg",
			"/icon-192.png", "/icon-512.png", "/apple-touch-icon.png" };

		if (c.auth.empty())
			return true;
		if (req.method == "GET" &&
		    std::find(std::begin(open), std::end(open), req.path) != std::end(open))
			return true;
		auto it = req.headers.find("authorization");
		return it != req.headers.end() && it->second == "Basic " + base64(c.auth);
	}

	// answers one connection; true when it was kept as an event client
	bool handle(Conn& fd)
	{
		Request req;
		Config c;

		{
			std::lock_guard<std::mutex> lk(mtx);
			c = cfg;
		}
		if (!read_request(fd, req)) {
			send_all(fd, error(400, "Bad Request"));
			return false;
		}
		if (!authorized(c, req)) {
			send_all(fd, response(401, "Unauthorized", "text/plain", "Unauthorized\n",
				"WWW-Authenticate: Basic realm=\"in10d\"\r\n"));
			return false;
		}

		std::string out;
		if (req.method == "GET" && req.path == "/api/state") {
			out = json_reply(build_state());
		} else if (req.method == "GET" && req.path == "/api/events") {
			if (event_clients.size() >= MAX_EVENT_CLIENTS) {
				send_all(fd, error(503, "Service Unavailable"));
				return false;
			}
			std::string s = build_state().dump();
			if (!send_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
					"Cache-Control: no-cache\r\nConnection: keep-alive\r\n\r\n"
					"retry: 3000\n\ndata: " + s + "\n\n"))
				return false;
			event_clients.push_back(fd);
			fd = Conn();
			return true;
		} else if (req.method == "POST" && (req.path == "/api/pin" || req.path == "/api/role")) {
			json j = json::parse(req.body, nullptr, false);
			if (!j.is_object())
				out = error(400, "Bad Request");
			else
				out = req.path == "/api/pin" ? set_pin(j) : set_role(j);
		} else if (req.method == "GET" && req.path == "/api/settings") {
			out = c.settings == "off" ? error(404, "Not Found") : get_settings(c);
		} else if (req.method == "POST" && req.path == "/api/settings") {
			json j = json::parse(req.body, nullptr, false);
			out = c.settings != "rw" ? error(403, "Forbidden")
				: j.is_object() ? set_setting(j) : error(400, "Bad Request");
		} else if (req.method == "POST" && req.path == "/api/file") {
			json j = json::parse(req.body, nullptr, false);
			out = j.is_object() ? set_file(j) : error(400, "Bad Request");
		} else if (req.method == "GET" && req.path == "/api/history") {
			out = get_history(c);
		} else if (req.method == "GET" && (req.path == "/api/logs" || req.path.rfind("/api/logs/", 0) == 0)) {
			out = c.logs ? serve_log(c, req.path) : error(404, "Not Found");
		} else if (req.method == "GET" && req.path.rfind("/api/", 0) != 0) {
			out = serve_file(c, req.path);
		} else {
			out = error(404, "Not Found");
		}
		send_all(fd, out);
		return false;
	}

	/* --- the plain HTTP port next to HTTPS --- */

	// the host of a Host header, without its port; empty when it is
	// not a plain name or address (it goes into a Location header)
	static std::string host_of(const std::string& h)
	{
		std::string host = h;

		if (!host.empty() && host[0] == '[') {
			size_t e = host.find(']');
			host = e == std::string::npos ? "" : host.substr(0, e + 1);
		} else {
			size_t c = host.find(':');
			if (c != std::string::npos)
				host.erase(c);
		}
		for (char ch : host)
			if (!std::isalnum((unsigned char)ch) && !std::strchr(".-_[]:", ch))
				return "";
		return host;
	}

	// SHA-256 of the CA certificate as AB:CD:..., empty without one
	static std::string fingerprint(const std::string& path)
	{
		std::string out;
#ifdef WEB_TLS
		FILE* f = std::fopen(path.c_str(), "r");
		if (!f)
			return out;
		X509* x = PEM_read_X509(f, nullptr, nullptr, nullptr);
		std::fclose(f);
		unsigned char md[EVP_MAX_MD_SIZE];
		unsigned int len = 0;
		if (x && X509_digest(x, EVP_sha256(), md, &len) == 1)
			for (unsigned int i = 0; i < len; i++)
				out += std::format("{}{:02X}", i ? ":" : "", md[i]);
		X509_free(x);
		ERR_clear_error();
#else
		(void)path;
#endif
		return out;
	}

	std::string setup_page(const Config& c, const std::string& https_url)
	{
		std::string fp = fingerprint(c.ca);
		std::string body = std::format(R"(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>in10d setup</title>
<style>body{{font:16px/1.5 system-ui,sans-serif;max-width:34rem;margin:2rem auto;padding:0 1rem}}
a.b{{display:block;margin:1rem 0;padding:.8rem;border-radius:.5rem;background:#f59e0b;color:#000;text-align:center;text-decoration:none;font-weight:600}}
code{{word-break:break-all;font-size:.85rem}}</style></head><body>
<h1>in10d</h1>
<p>To open in10d securely this device has to trust its certificate once.</p>
{}
<a class="b" href="{}">Open in10d</a>
</body></html>
)", fp.empty() ? std::string("<p>No CA certificate configured (<code>ca</code>).</p>") :
			std::format(R"(<a class="b" href="/ca.crt">1. Download the certificate</a>
<p>2. Install it as a <b>CA certificate</b>. Android: Settings &gt; Security &gt;
Encryption &amp; credentials &gt; Install a certificate &gt; CA certificate.
iOS: Settings &gt; Profile Downloaded &gt; Install, then General &gt; About &gt;
Certificate Trust Settings &gt; full trust.</p>
<p>3. Before installing, check that its SHA-256 fingerprint is the one
<code>web-cert.sh</code> printed on the board:<br><code>{}</code></p>)", fp),
			https_url);

		return response(200, "OK", "text/html; charset=utf-8", body);
	}

	// one request on the plain port: the CA certificate, the setup page
	// or a redirect to HTTPS - never the page or the API
	void handle_plain(Conn& conn)
	{
		Request req;
		Config c;

		{
			std::lock_guard<std::mutex> lk(mtx);
			c = cfg;
		}
		if (!read_request(conn, req) || req.method != "GET") {
			send_all(conn, error(400, "Bad Request"));
			return;
		}
		auto h = req.headers.find("host");
		std::string host = h == req.headers.end() ? "" : host_of(h->second);
		if (host.empty()) {
			send_all(conn, error(400, "Bad Request"));
			return;
		}
		std::string https = std::format("https://{}{}", host,
			c.port == 443 ? std::string() : ":" + std::to_string(c.port));

		if (req.path == "/ca.crt") {
			std::ifstream f(c.ca, std::ios::binary);
			std::ostringstream ss;
			if (c.ca.empty() || !f) {
				send_all(conn, error(404, "Not Found"));
				return;
			}
			ss << f.rdbuf();
			send_all(conn, response(200, "OK", "application/x-x509-ca-cert", ss.str(),
				"Content-Disposition: attachment; filename=\"in10d-ca.crt\"\r\n"));
		} else if (req.path == "/" || req.path == "/setup") {
			send_all(conn, setup_page(c, https + "/"));
		} else {
			send_all(conn, response(301, "Moved Permanently", "text/plain", "",
				"Location: " + https + req.path + "\r\n"));
		}
	}

	/* --- the server --- */

	void push_state(bool force)
	{
		if (event_clients.empty())
			return;
		std::string s = build_state().dump();
		if (!force && s == last_state)
			return;
		last_state = s;
		broadcast("data: " + s + "\n\n");
	}

	void broadcast(const std::string& msg)
	{
		for (auto it = event_clients.begin(); it != event_clients.end(); ) {
			if (send_all(*it, msg)) {
				++it;
				continue;
			}
			conn_close(*it);
			it = event_clients.erase(it);
		}
	}

	void accept_one(bool plain)
	{
		int fd = ::accept4(plain ? plain_fd : listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
		timeval tv{ RECV_TIMEOUT_S, 0 };

		if (fd < 0)
			return;
		// without the timeouts one slow client would stall the server
		if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
		    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
			logger->warn(std::format("web: socket timeout: {}", std::strerror(errno)));
			::close(fd);
			return;
		}
		Conn c{ fd, nullptr };
		if (plain) {
			handle_plain(c);
			conn_close(c);
			return;
		}
#ifdef WEB_TLS
		if (ctx) {
			c.ssl = SSL_new(ctx);
			if (!c.ssl || SSL_set_fd(c.ssl, fd) != 1 || SSL_accept(c.ssl) != 1) {
				// plain HTTP, an untrusted certificate, a port scan
				ERR_clear_error();
				if (c.ssl)
					SSL_free(c.ssl);
				c.ssl = nullptr;
				conn_close(c);
				return;
			}
		}
#endif
		if (!handle(c))
			conn_close(c);
	}

	void run()
	{
		using clock = std::chrono::steady_clock;
		auto last_build = clock::now();
		auto last_ping = clock::now();
		sigset_t pipe;

		// SSL_write() cannot pass MSG_NOSIGNAL: a client gone in the
		// middle of a write must not kill the daemon. Blocked for this
		// thread only, a SIGPIPE raised here then stays pending.
		sigemptyset(&pipe);
		sigaddset(&pipe, SIGPIPE);
		pthread_sigmask(SIG_BLOCK, &pipe, nullptr);

		while (!stop) {
			// plain_fd -1 is skipped by poll()
			std::vector<pollfd> fds{ { listen_fd, POLLIN, 0 }, { wake[0], POLLIN, 0 },
				{ plain_fd, POLLIN, 0 } };
			for (const Conn& c : event_clients)
				fds.push_back({ c.fd, POLLIN, 0 });

			int n = ::poll(fds.data(), fds.size(), 1000);
			if (stop)
				break;
			if (n > 0) {
				// an event client only ever sends when it goes away
				for (size_t i = 3; i < fds.size(); i++) {
					if (!fds[i].revents)
						continue;
					for (auto it = event_clients.begin(); it != event_clients.end(); ++it) {
						if (it->fd != fds[i].fd)
							continue;
						conn_close(*it);
						event_clients.erase(it);
						break;
					}
				}
				if (fds[0].revents & POLLIN)
					accept_one(false);
				if (fds[2].revents & POLLIN)
					accept_one(true);
			}

			auto now = clock::now();
			if (dirty.exchange(false) || now - last_build >= std::chrono::seconds(REFRESH_S)) {
				last_build = now;
				push_state(false);
			}
			if (now - last_ping >= std::chrono::seconds(PING_S)) {
				last_ping = now;
				broadcast(": ping\n\n");
			}
		}
	}

	int open_listen(const Config& c, int port_no)
	{
		addrinfo hints{};
		addrinfo* res = nullptr;
		std::string port = std::to_string(port_no);
		int fd = -1;

		hints.ai_family = c.bind.empty() ? AF_INET6 : AF_UNSPEC;
		hints.ai_socktype = SOCK_STREAM;
		hints.ai_flags = AI_PASSIVE;
		int rc = getaddrinfo(c.bind.empty() ? nullptr : c.bind.c_str(), port.c_str(), &hints, &res);
		if (rc != 0 && c.bind.empty()) {
			// no IPv6 at all
			hints.ai_family = AF_INET;
			rc = getaddrinfo(nullptr, port.c_str(), &hints, &res);
		}
		if (rc != 0) {
			logger->error(std::format("web: {}:{}: {}", c.bind, port_no, gai_strerror(rc)));
			return -1;
		}
		for (addrinfo* a = res; a; a = a->ai_next) {
			fd = ::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
			if (fd < 0)
				continue;
			int one = 1, zero = 0;
			// without it only a restart soon after a stop may fail to bind
			if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
				logger->warn(std::format("web: SO_REUSEADDR: {}", std::strerror(errno)));
			// "" is every address, IPv4 too
			if (a->ai_family == AF_INET6 && c.bind.empty())
				if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero)) != 0)
					logger->warn(std::format("web: IPv6 only, {}", std::strerror(errno)));
			if (::bind(fd, a->ai_addr, a->ai_addrlen) == 0 && ::listen(fd, 8) == 0)
				break;
			::close(fd);
			fd = -1;
		}
		freeaddrinfo(res);
		if (fd < 0)
			logger->error(std::format("web: cannot listen on {}:{}: {}", c.bind, port_no,
				std::strerror(errno)));
		return fd;
	}

	// the TLS context of the config, false when it cannot be had
	bool tls_init(const Config& c)
	{
		if (c.cert.empty() && c.key.empty())
			return true;
#ifdef WEB_TLS
		auto fail = [&](const char* what, const std::string& file) {
			char err[256] = "";
			ERR_error_string_n(ERR_get_error(), err, sizeof(err));
			ERR_clear_error();
			logger->error(std::format("web: {} {}: {}", what, file, err));
			SSL_CTX_free(ctx);
			ctx = nullptr;
			return false;
		};
		ctx = SSL_CTX_new(TLS_server_method());
		if (!ctx)
			return fail("no TLS context for", c.cert);
		SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
		if (SSL_CTX_use_certificate_chain_file(ctx, c.cert.c_str()) != 1)
			return fail("certificate", c.cert);
		if (SSL_CTX_use_PrivateKey_file(ctx, c.key.c_str(), SSL_FILETYPE_PEM) != 1 ||
		    SSL_CTX_check_private_key(ctx) != 1)
			return fail("key", c.key);
		return true;
#else
		logger->error("web: cert and key given, but built without OpenSSL: not started");
		return false;
#endif
	}

	void tls_free()
	{
#ifdef WEB_TLS
		SSL_CTX_free(ctx);
#endif
		ctx = nullptr;
	}

	void start_server()
	{
		Config c;
		{
			std::lock_guard<std::mutex> lk(mtx);
			c = cfg;
		}
		std::error_code ec;
		cert_time = std::filesystem::last_write_time(c.cert, ec);
		// never plain HTTP where HTTPS was asked for
		if (!tls_init(c))
			return;
		listen_fd = open_listen(c, c.port);
		if (listen_fd < 0) {
			tls_free();
			return;
		}
		// the way in to HTTPS; without it HTTPS works all the same
		if (ctx && c.http_port > 0)
			plain_fd = open_listen(c, c.http_port);
		if (::pipe2(wake, O_CLOEXEC) != 0) {
			::close(listen_fd);
			if (plain_fd >= 0)
				::close(plain_fd);
			listen_fd = plain_fd = -1;
			tls_free();
			return;
		}
		stop = false;
		dirty = true;
		worker = std::thread([this] { run(); });
		logger->info(std::format("web: {} on {}:{}", ctx ? "https" : "http",
			c.bind.empty() ? "*" : c.bind, c.port));
		if (plain_fd >= 0)
			logger->info(std::format("web: the CA certificate over http on {}:{}",
				c.bind.empty() ? "*" : c.bind, c.http_port));
	}

	void stop_server()
	{
		if (!worker.joinable())
			return;
		stop = true;
		if (::write(wake[1], "x", 1) < 0) {
			// the poll times out within a second anyway
		}
		worker.join();
		for (Conn& c : event_clients)
			conn_close(c);
		event_clients.clear();
		tls_free();
		last_state.clear();
		::close(listen_fd);
		if (plain_fd >= 0)
			::close(plain_fd);
		::close(wake[0]);
		::close(wake[1]);
		listen_fd = plain_fd = wake[0] = wake[1] = -1;
	}

public:
	void info() override
	{
		std::cout << "Web Version 1.0" << std::endl;
	}

	void init(ILogger* logger, IDevices* devices) override
	{
		this->logger = logger;
		this->devices = devices;
		// the server starts with the config, see config_set()
	}

	void exit() override
	{
		stop_server();
		logger = nullptr;
		devices = nullptr;
	}

	json options_schema() const override
	{
		auto fixed = [](json d, const char* type, const char* doc) {
			return json{ { "default", d }, { "type", type }, { "doc", doc }, { "web", false } };
		};
		return json{
			{ "port", fixed(8080, "number", "the port of the page") },
			{ "bind", fixed("", "string", "the address to listen on, all when empty") },
			{ "root", fixed("/usr/share/in10dfs/web", "string", "the directory of the page's files") },
			{ "auth", { { "default", "" }, { "type", "string" }, { "secret", true }, { "web", false },
				{ "doc", "user:password for the page, none when empty" } } },
			{ "cert", fixed("", "string", "TLS certificate (PEM): HTTPS when set") },
			{ "key", fixed("", "string", "TLS private key (PEM)") },
			{ "http_port", fixed(0, "number", "with HTTPS: a plain HTTP port for the CA and a redirect, 0 none") },
			{ "ca", fixed("", "string", "the CA certificate offered on the HTTP port") },
			{ "logs", { { "default", true }, { "type", "bool" }, { "doc", "the Logs tab: reports and the journal" } } },
			{ "reports", { { "default", "/opt/lib/in10dfs/reports" }, { "type", "string" },
				{ "doc", "the directory of the daily reports" } } },
			{ "journalctl", fixed("journalctl", "string", "the journalctl to run for the Logs tab") },
			{ "settings", { { "default", "rw" }, { "type", "string" }, { "enum", { "rw", "ro", "off" } }, { "web", false },
				{ "doc", "the Settings tab: rw edit, ro show only, off none" } } },
			{ "influx", { { "default", "http://localhost:8086" }, { "type", "string" },
				{ "doc", "the InfluxDB (http://host:port) of the sparklines, none when empty" } } },
			{ "influx_db", { { "default", "in10d" }, { "type", "string" }, { "doc", "its database" } } },
		};
	}

	json config_get() const override
	{
		std::lock_guard<std::mutex> lk(mtx);

		return json{ { "port", cfg.port }, { "bind", cfg.bind },
			{ "root", cfg.root }, { "auth", cfg.auth },
			{ "cert", cfg.cert }, { "key", cfg.key },
			{ "http_port", cfg.http_port }, { "ca", cfg.ca },
			{ "logs", cfg.logs }, { "reports", cfg.reports }, { "journalctl", cfg.journalctl },
			{ "settings", cfg.settings }, { "influx", cfg.influx }, { "influx_db", cfg.influx_db } };
	}

	void config_set(const json& j) override
	{
		Config c;

		if (j.is_object()) {
			get(j, "port", c.port);
			get(j, "bind", c.bind);
			get(j, "root", c.root);
			get(j, "auth", c.auth);
			get(j, "cert", c.cert);
			get(j, "key", c.key);
			get(j, "http_port", c.http_port);
			get(j, "ca", c.ca);
			get(j, "logs", c.logs);
			get(j, "reports", c.reports);
			get(j, "journalctl", c.journalctl);
			get(j, "settings", c.settings);
			get(j, "influx", c.influx);
			get(j, "influx_db", c.influx_db);
		}
		if (c.settings != "rw" && c.settings != "ro" && c.settings != "off")
			c.settings = "rw";
		if (c.http_port < 0 || c.http_port > 65535 || c.http_port == c.port) {
			if (c.http_port)
				logger->error(std::format("web: http_port {} not usable, none", c.http_port));
			c.http_port = 0;
		}
		if (c.port < 0 || c.port > 65535) {
			logger->error(std::format("web: port {} out of range, 8080 it is", c.port));
			c.port = Config().port;
		}
		{
			std::lock_guard<std::mutex> lk(mtx);
			// root and auth are read per request, the address and
			// the certificate need a new socket
			std::error_code ec;
			bool renewed = !c.cert.empty() &&
				std::filesystem::last_write_time(c.cert, ec) != cert_time;
			if (worker.joinable() && c.port == cfg.port && c.bind == cfg.bind &&
			    c.cert == cfg.cert && c.key == cfg.key && c.http_port == cfg.http_port &&
			    !renewed) {
				cfg = std::move(c);
				return;
			}
			cfg = std::move(c);
		}
		stop_server();
		start_server();
	}

	/* "tmin -1.8\n...fetched 10:00, next 13:00\n" into an object; while
	   there are no values only {"status": "waiting"} or the error, so the
	   page can tell why; null without the file */
	static json parse_weather(const std::string& text)
	{
		static const char* keys[] = { "tmin", "tmax", "temp", "rain", "rain_prob",
			"sun", "clouds" };
		std::istringstream in(text);
		std::string line;
		json w = json::object();

		while (std::getline(in, line)) {
			size_t sp = line.find(' ');
			if (sp == std::string::npos)
				continue;
			std::string k = line.substr(0, sp), v = line.substr(sp + 1);
			if (k == "fetched") {
				w["fetched"] = v.substr(0, v.find(','));
				continue;
			}
			if (std::find_if(std::begin(keys), std::end(keys),
					[&](const char* x) { return k == x; }) == std::end(keys))
				continue;
			char* end = nullptr;
			double d = std::strtod(v.c_str(), &end);
			w[std::move(k)] = end != v.c_str() ? json(std::round(d * 10) / 10) : json(nullptr);
		}
		if (w.contains("tmin"))
			return w;
		std::string first = text.substr(0, text.find('\n'));
		return first.empty() ? json(nullptr) : json{ { "status", first } };
	}

	/* a panel's switch: only a file one of them has, written in action() */
	std::string set_file(const json& j)
	{
		std::string path, text;
		bool on = false;

		if (!get(j, "path", path))
			return error(400, "Bad Request");
		bool is_text = get(j, "value", text);
		if (!is_text && !get(j, "value", on))
			return error(400, "Bad Request");
		if (is_text && (text.empty() || text.size() > CONTROL_MAX
				|| std::any_of(text.begin(), text.end(), [](char c) { return (unsigned char)c < ' '; })))
			return error(400, "Bad Request");
		std::lock_guard<std::mutex> lk(wx_mtx);
		if (is_text ? !controls.count(path) : !switches.count(path))
			return error(403, "Forbidden");
		if (writes.size() >= 16)
			return error(503, "Service Unavailable");
		if (!is_text)
			text = on ? "1" : "0";
		logger->info(std::format("web: {} {}", path, text));
		writes.emplace_back(std::move(path), std::move(text));
		return json_reply(json{ { "ok", true } });
	}

	/* --- settings --- */

	static bool secret_name(const std::string& k)
	{
		std::string l = k;
		std::transform(l.begin(), l.end(), l.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
		for (const char* w : { "token", "password", "passwd", "secret", "auth", "apikey", "api_key" })
			if (l.find(w) != std::string::npos)
				return true;
		return l == "key" || l.ends_with("_key");
	}

	/* secrets of options as "********" when set, by the schema or by
	   their name */
	static void mask(json& opts, const json& schema)
	{
		if (!opts.is_object())
			return;
		for (auto& [k, v] : opts.items()) {
			const json* sc = schema.is_object() && schema.contains(k) ? &schema[k] : nullptr;
			bool leaf = sc && sc->is_object() && (sc->contains("default") || sc->contains("type"));
			if (v.is_object() && !leaf) {
				mask(v, sc ? *sc : json());
				continue;
			}
			bool secret = leaf ? sc->value("secret", false) : secret_name(k);
			if (secret && !(v.is_string() && v.get_ref<const std::string&>().empty()) && !v.is_null())
				v = "********";
		}
	}

	void read_settings()
	{
		json all = files->settings_all();
		if (!all.is_array())
			all = json::array();
		for (auto& p : all)
			if (p.is_object() && p.contains("options"))
				mask(p["options"], p.value("schema", json()));
		std::lock_guard<std::mutex> lk(wx_mtx);
		settings = std::move(all);
	}

	std::string get_settings(const Config& c)
	{
		std::lock_guard<std::mutex> lk(wx_mtx);
		return json_reply(json{ { "mode", c.settings }, { "plugins", settings },
			{ "errors", setting_errors } });
	}

	/* a value the setting takes, by its schema; the error else */
	static std::string check_value(const json& leaf, const std::string& v)
	{
		std::string type = leaf.value("type", "");
		if (type.empty() && leaf.contains("default")) {
			const json& d = leaf["default"];
			type = d.is_boolean() ? "bool" : d.is_number() ? "number" : d.is_string() ? "string" : "json";
		}
		if (type == "number") {
			json n = json::parse(v, nullptr, false);
			if (!n.is_number())
				return "not a number";
			double x = n.get<double>();
			if (leaf.contains("min") && leaf["min"].is_number() && x < leaf["min"].get<double>())
				return "below " + leaf["min"].dump();
			if (leaf.contains("max") && leaf["max"].is_number() && x > leaf["max"].get<double>())
				return "above " + leaf["max"].dump();
		} else if (type == "bool") {
			if (v != "true" && v != "false")
				return "true or false";
		} else if (type == "json") {
			if (json::parse(v, nullptr, false).is_discarded())
				return "not JSON";
		}
		if (leaf.contains("enum") && leaf["enum"].is_array()) {
			bool ok = false;
			for (const auto& e : leaf["enum"])
				ok = ok || (e.is_string() ? e.get<std::string>() == v : e.dump() == v);
			if (!ok)
				return "not one of " + leaf["enum"].dump();
		}
		return "";
	}

	std::string set_setting(const json& j)
	{
		std::string plugin, value;
		auto pit = j.find("path");
		if (!get(j, "plugin", plugin) || !get(j, "value", value) || pit == j.end()
				|| !pit->is_array() || pit->empty() || pit->size() > 8 || value.size() > 4096)
			return error(400, "Bad Request");
		std::vector<std::string> path;
		for (const auto& k : *pit) {
			if (!k.is_string() || k.get_ref<const std::string&>().empty())
				return error(400, "Bad Request");
			path.push_back(k.get<std::string>());
		}
		// a script's options only, never its path
		if (plugin == "jsengine" && (path.size() < 3 || path[1] != "options"))
			return error(403, "Forbidden");
		std::lock_guard<std::mutex> lk(wx_mtx);
		const json* entry = nullptr;
		for (const auto& p : settings)
			if (p.is_object() && p.value("name", "") == plugin)
				entry = &p;
		if (!entry)
			return error(404, "Not Found");
		static const json none;
		auto sit = entry->find("schema");
		const json* leaf = Plugin::schema_at(sit != entry->end() ? *sit : none, path);
		if (leaf) {
			if (!leaf->value("web", true))
				return error(403, "Forbidden");
			std::string why = check_value(*leaf, value);
			if (!why.empty())
				return json_reply(json{ { "ok", false }, { "error", why } }, 400);
		} else {
			// not in the schema: one that is set and plain only
			auto oit = entry->find("options");
			if (oit == entry->end())
				return error(403, "Forbidden");
			const json* n = &*oit;
			for (const auto& k : path) {
				if (!n->is_object() || !n->contains(k))
					return error(403, "Forbidden");
				n = &(*n)[k];
			}
			if (!(n->is_number() || n->is_string() || n->is_boolean()) || secret_name(path.back()))
				return error(403, "Forbidden");
		}
		if (setting_writes.size() >= 16)
			return error(503, "Service Unavailable");
		std::string key = plugin;
		for (const auto& k : path)
			key += "/" + k;
		logger->info(std::format("web: setting {}", key));
		setting_writes.push_back({ std::move(plugin), std::move(path), std::move(value) });
		return json_reply(json{ { "ok", true } });
	}

	/* the settings asked for since: written, the errors kept */
	bool do_setting_writes()
	{
		std::vector<SettingWrite> todo;
		{
			std::lock_guard<std::mutex> lk(wx_mtx);
			todo.swap(setting_writes);
		}
		for (const auto& w : todo) {
			int r = files->setting_write(w.plugin, w.path, w.value);
			std::string key = w.plugin;
			for (const auto& k : w.path)
				key += "/" + k;
			std::lock_guard<std::mutex> lk(wx_mtx);
			if (r < 0) {
				setting_errors[key] = std::strerror(-r);
				logger->warn(std::format("web: setting {}: {}", key, std::strerror(-r)));
			} else {
				setting_errors.erase(key);
			}
		}
		return !todo.empty();
	}

	/* one card of a web/ file, only what the page shows; null when it
	   has no title */
	static json panel_of(const json& c, const std::string& src, std::set<std::string>& sw)
	{
		std::string title;
		if (!c.is_object() || !get(c, "title", title) || title.empty())
			return json(nullptr);
		json rows = json::array();
		auto it = c.find("rows");
		if (it != c.end() && it->is_array())
			for (const auto& r : *it) {
				if (!r.is_object())
					continue;
				json row = json::object();
				std::string label, value, path;
				get(r, "label", label);
				row["label"] = std::move(label);
				auto v = r.find("value");
				if (v != r.end() && v->is_string())
					row["value"] = *v;
				else if (v != r.end() && v->is_number())
					row["value"] = v->dump();
				auto o = r.find("on");
				if (o != r.end() && o->is_boolean())
					row["on"] = *o;
				if (get(r, "switch", path) && !path.empty()) {
					sw.insert(path);
					row["switch"] = std::move(path);
				}
				rows.push_back(std::move(row));
				if (rows.size() >= 64)
					break;
			}
		double order = 100;
		auto o = c.find("order");
		if (o != c.end() && o->is_number())
			order = o->get<double>();
		return json{ { "id", src + "/" + title }, { "title", title },
			{ "order", order }, { "rows", rows } };
	}

	void read_panels()
	{
		std::vector<char> buf(PANEL_MAX);
		json list = json::array();
		std::set<std::string> sw;

		for (const auto& path : files->file_list("web/")) {
			int n = files->file_read(path, buf.data(), buf.size());
			if (n <= 0)
				continue;
			json j = json::parse(std::string(buf.data(), (size_t)n), nullptr, false);
			if (j.is_object())
				j = json::array({ j });
			if (!j.is_array())
				continue;
			for (const auto& c : j) {
				json p = panel_of(c, path, sw);
				if (!p.is_null())
					list.push_back(std::move(p));
			}
		}
		std::stable_sort(list.begin(), list.end(), [](const json& a, const json& b) {
			return a["order"].get<double>() < b["order"].get<double>();
		});
		std::lock_guard<std::mutex> lk(wx_mtx);
		switches = std::move(sw);
		if (list != panels) {
			panels = std::move(list);
			dirty = true;
		}
	}

	/* the switches asked for since, then the panels anew */
	bool do_writes()
	{
		std::vector<std::pair<std::string, std::string>> todo;
		{
			std::lock_guard<std::mutex> lk(wx_mtx);
			todo.swap(writes);
		}
		for (const auto& [path, v] : todo) {
			int r = files->file_write(path, v.data(), v.size());
			if (r < 0)
				logger->warn(std::format("web: {}: {}", path, std::strerror(-r)));
		}
		return !todo.empty();
	}

	void read_weather()
	{
		char buf[512];
		int n = files ? files->file_read("status/weather", buf, sizeof(buf)) : -ENOENT;
		json w = n > 0 ? parse_weather(std::string(buf, (size_t)n)) : json(nullptr);

		std::lock_guard<std::mutex> lk(wx_mtx);
		if (w != weather) {
			weather = std::move(w);
			dirty = true;
		}
	}

	/* heating/state, and the controls it names: below heating/ only,
	   the page must not reach any other file through it */
	void read_heating()
	{
		std::vector<char> buf(PANEL_MAX);
		int n = files->file_read("heating/state", buf.data(), buf.size());
		json h = n > 0 ? json::parse(std::string(buf.data(), (size_t)n), nullptr, false) : json(nullptr);
		std::set<std::string> ctl;
		if (!h.is_object())
			h = nullptr;
		else {
			auto it = h.find("controls");
			if (it != h.end() && it->is_array())
				for (const auto& c : *it)
					if (c.is_string() && c.get_ref<const std::string&>().starts_with("heating/")
						&& c.get_ref<const std::string&>().find("..") == std::string::npos)
						ctl.insert(c.get<std::string>());
			h.erase("controls");
		}
		std::lock_guard<std::mutex> lk(wx_mtx);
		controls = std::move(ctl);
		if (h != heating) {
			heating = std::move(h);
			dirty = true;
		}
	}

	int action(const ActionEvent& ev) override
	{
		switch (ev.code) {
		case ACT_PERIODIC_SECOND:
			if (!files)
				return 0;
			// weather.js changes it a few times a day at most
			if (wx_tick % 600 == 0)
				read_weather();
			if (do_setting_writes() || wx_tick % SETTINGS_S == 0)
				read_settings();
			if (do_writes()) {
				read_panels();
				read_heating();
			} else {
				if (wx_tick % PANEL_S == 0)
					read_panels();
				if (wx_tick % HEAT_S == 0)
					read_heating();
			}
			wx_tick++;
			return 0;
		case ACT_READY:
			if (files) {
				read_weather();
				read_panels();
				read_heating();
				read_settings();
			}
			dirty = true;
			return 0;
		case ACT_DEV_CHANGE:
			dirty = true;
			return 0;
		default:
			return 0;
		}
	}
};

extern "C" Plugin* create_plugin() {
	return new Web();
}

extern "C" void destroy_plugin(Plugin* p) {
	delete p;
}
