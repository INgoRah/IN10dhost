/*
 * The lights for Alexa, as a Hue bridge would offer them: an Echo on the
 * LAN finds them by itself ("Alexa, discover devices") and switches them
 * directly, without a skill or a cloud account of ours. The same as
 * Tasmota's Hue emulation.
 *
 *   SSDP   UDP 239.255.255.250:1900: the Echo's M-SEARCH is answered
 *          with where the bridge is (LOCATION .../description.xml)
 *   HTTP   GET  /description.xml           the bridge description
 *          POST /api                       "pairing", any user is fine
 *          GET  /api/<user>[/config]       the bridge with its lights
 *          GET  /api/<user>/lights[/<id>]  the lights, their state
 *          PUT  /api/<user>/lights/<id>/state  {"on": true, "bri": 1..254}
 *
 * A light is an output pin with one of the roles (default: light). A
 * PWM pin is dimmable (bri 1..254 is level 1..100 %), a plain one only
 * on and off. Its name is the pin's name with spaces for underscores
 * ("Büro_Schrank" is "Büro Schrank"), or one given in "names"; the
 * id and uniqueid come from rom and pin, so they stay the same over a
 * restart and with other pins added.
 *
 * Config (plugins/hue in in10d.json), all optional:
 *   port       80; the Echo asks port 80 only, anything else is for tests
 *   ssdp_port  1900, the same
 *   ip         the address told to the Echo; "" takes the one its
 *              search came in on
 *   roles      ["light"]; e.g. ["light", "socket"] for sockets too
 *   exclude    ["29.0200FDFF6677F8/2", ...]: pins (rom/pin) left out
 *   names      {"29.0501FAFE66779D/1": "TV Wand", ...}: other names
 *
 * Files: status/hue, the lights with their ids and what the Echo did.
 *
 * Anyone in the LAN can switch the lights this way, as with a real
 * bridge. Port 80 must be free (not the web plugin, not ioBroker's).
 *
 * Nothing here may throw: the daemon links its own copy of the C++
 * runtime (-static-libgcc/-static-libstdc++), an exception raised in a
 * plugin cannot be unwound and aborts. json is parsed without
 * exceptions, its values are checked before they are read.
 */
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstring>
#include <ctime>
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
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include "plugin.h"
#include "interface/ds2408.h"

namespace {

constexpr size_t MAX_REQUEST = 16 * 1024;
constexpr int RECV_TIMEOUT_S = 2;
constexpr const char* SSDP_GROUP = "239.255.255.250";
constexpr const char* STATUS_FILE = "status/hue";

uint64_t rom_to_code(std::string s)
{
	size_t dot = s.find('.');

	if (dot != std::string::npos)
		s.erase(dot, 1);
	return std::strtoull(s.c_str(), nullptr, 16);
}

/* a pin name as Alexa can match it: "Büro_Schrank" is "Büro Schrank" */
std::string spoken(std::string s)
{
	std::replace(s.begin(), s.end(), '_', ' ');
	return s;
}

uint32_t fnv32(const std::string& s)
{
	uint32_t h = 2166136261u;

	for (unsigned char c : s) {
		h ^= c;
		h *= 16777619u;
	}
	return h;
}

std::string lower(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
	return s;
}

struct Config {
	int port = 80;
	int ssdp_port = 1900;
	std::string ip;
	std::vector<PinRole> roles{ PinRole::light };
	std::set<std::string> exclude;
	std::map<std::string, std::string> names;
};

/* a light as the Echo sees it */
struct Light {
	std::string id;       // "1234567", stable
	std::string key;      // "29.0501FAFE66779D/1"
	std::string rom;
	int pin = 0;
	std::string name;
	bool pwm = false;
	bool on = false;
	int bri = 254;        // 1..254
};

struct Request {
	std::string method;
	std::string path;
	std::map<std::string, std::string> headers;
	std::string body;
};

} // namespace

class Hue : public Plugin {
private:
	ILogger* logger = nullptr;
	IDevices* devices = nullptr;

	mutable std::mutex mtx; // cfg, last_bri, the counters
	Config cfg;
	// the brightness a PWM light had when it was switched off, so on
	// comes back to it
	std::map<std::string, int> last_bri;
	// what the Echo did, for status/hue
	std::string last_search, last_request;
	unsigned searches = 0, requests = 0, switched = 0;

	std::thread worker;
	std::atomic<bool> stop{false};
	int http_fd = -1, ssdp_fd = -1;
	int wake[2] = { -1, -1 };
	// the bridge's identity, from the interface's MAC
	std::string mac12 = "000000000000";

	static std::string now_text()
	{
		std::time_t t = std::time(nullptr);
		std::tm tm{};
		localtime_r(&t, &tm);
		char buf[16];
		std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
		return buf;
	}

	/* --- the lights --- */

	std::vector<Light> lights()
	{
		Config c;
		std::map<std::string, int> bri;
		{
			std::lock_guard<std::mutex> lk(mtx);
			c = cfg;
			bri = last_bri;
		}
		std::vector<Light> out;
		std::set<std::string> ids;

		for (const auto& p : devices->pins()) {
			if (!p.output || std::find(c.roles.begin(), c.roles.end(), p.role) == c.roles.end())
				continue;
			Light l;
			l.key = p.rom + "/" + std::to_string(p.pin);
			if (c.exclude.count(l.key))
				continue;
			l.rom = p.rom;
			l.pin = p.pin;
			auto n = c.names.find(l.key);
			l.name = n != c.names.end() ? n->second : spoken(p.name);
			l.pwm = p.pwm;
			l.on = p.on;
			if (p.pwm) {
				if (p.level > 0)
					l.bri = std::clamp((int)std::lround(p.level * 254.0 / 100), 1, 254);
				else {
					auto b = bri.find(l.key);
					l.bri = b != bri.end() ? b->second : 254;
				}
			}
			// a number of up to 7 digits, the same for the pin every time;
			// a clash (unlikely) takes the next free one
			uint32_t id = fnv32(l.key) % 9000000 + 1000000;
			while (ids.count(std::to_string(id)))
				id++;
			l.id = std::to_string(id);
			ids.insert(l.id);
			out.push_back(std::move(l));
		}
		return out;
	}

	std::string uniqueid(const Light& l) const
	{
		uint32_t h = fnv32(l.key);
		// a Hue uniqueid: a MAC-like 8 bytes and an endpoint
		return std::format("00:17:88:01:{:02x}:{:02x}:{:02x}:{:02x}-0b",
			(h >> 24) & 0xff, (h >> 16) & 0xff, (h >> 8) & 0xff, h & 0xff);
	}

	json light_json(const Light& l) const
	{
		return json{
			{ "state", { { "on", l.on }, { "bri", l.bri }, { "alert", "none" },
				{ "mode", "homeautomation" }, { "reachable", true } } },
			{ "type", "Dimmable light" },
			{ "name", l.name },
			{ "modelid", "LWB010" },
			{ "manufacturername", "Philips" },
			{ "productname", "Hue white lamp" },
			{ "uniqueid", uniqueid(l) },
			{ "swversion", "1.46.13_r26312" },
		};
	}

	json lights_json()
	{
		json all = json::object();

		for (const auto& l : lights())
			all[l.id] = light_json(l);
		return all;
	}

	json config_json(const std::string& ip) const
	{
		return json{
			{ "name", "in10d" },
			{ "mac", mac_colons() },
			{ "bridgeid", bridge_id() },
			{ "modelid", "BSB002" },
			{ "apiversion", "1.24.0" },
			{ "swversion", "1935144040" },
			{ "ipaddress", ip },
			{ "dhcp", true },
			{ "linkbutton", true },
			{ "zigbeechannel", 15 },
		};
	}

	/* the state of a light changed by the Echo: {"on": .., "bri": ..} */
	json set_state(const std::string& id, const std::string& body)
	{
		json j = json::parse(body, nullptr, false);
		std::string base = "/lights/" + id + "/state/";

		if (!j.is_object())
			return error_json(2, "/lights/" + id + "/state", "body contains invalid json");
		for (const auto& l : lights()) {
			if (l.id != id)
				continue;
			auto* d = dynamic_cast<IDS2408*>(devices->get_dev(rom_to_code(l.rom)));
			if (!d)
				return error_json(3, "/lights/" + id, "resource not available");
			bool has_on = j.contains("on") && j["on"].is_boolean();
			bool has_bri = j.contains("bri") && j["bri"].is_number();
			bool on = has_on ? j["on"].get<bool>() : (has_bri ? true : l.on);
			int bri = has_bri ? std::clamp((int)std::lround(j["bri"].get<double>()), 1, 254) : l.bri;
			bool ok;

			if (l.pwm) {
				int level = on ? std::clamp((int)std::lround(bri * 100.0 / 254), 1, 100) : 0;
				// coverity[sleep] - a bus transaction, on this thread only
				ok = d->level_set((uint8_t)l.pin, (uint8_t)level) == 0xAA;
				std::lock_guard<std::mutex> lk(mtx);
				if (ok)
					last_bri[l.key] = bri;
			} else {
				// coverity[sleep] - a bus transaction, on this thread only
				ok = d->pin_switch((uint8_t)l.pin, on ? ON : OFF) == 0;
			}
			if (!ok) {
				logger->warn(std::format("hue: {} ({}) not switched", l.name, l.key));
				return error_json(901, "/lights/" + id, "internal error, device not switched");
			}
			{
				std::lock_guard<std::mutex> lk(mtx);
				switched++;
			}
			logger->info(std::format("hue: {} ({}) {}{}", l.name, l.key, on ? "on" : "off",
				l.pwm && on ? std::format(" {}%", (int)std::lround(bri * 100.0 / 254)) : ""));
			json res = json::array();
			if (j.contains("on"))
				res.push_back({ { "success", { { base + "on", on } } } });
			if (has_bri)
				res.push_back({ { "success", { { base + "bri", bri } } } });
			if (res.empty())
				res.push_back({ { "success", { { base + "on", on } } } });
			return res;
		}
		return error_json(3, "/lights/" + id, "resource, /lights/" + id + ", not available");
	}

	static json error_json(int type, const std::string& address, const std::string& text)
	{
		return json::array({ { { "error", { { "type", type }, { "address", address },
			{ "description", text } } } } });
	}

	/* --- identity --- */

	std::string mac_colons() const
	{
		std::string s;
		for (size_t i = 0; i < 12; i += 2)
			s += (i ? ":" : "") + mac12.substr(i, 2);
		return s;
	}

	std::string bridge_id() const
	{
		std::string up = mac12;
		std::transform(up.begin(), up.end(), up.begin(), [](unsigned char c) { return std::toupper(c); });
		return up.substr(0, 6) + "FFFE" + up.substr(6);
	}

	std::string uuid() const
	{
		return "2f402f80-da50-11e1-9b23-" + mac12;
	}

	/* the MAC of the interface with that address, 12 hex digits */
	static std::string mac_of(const std::string& ip)
	{
		ifaddrs* ifs = nullptr;
		std::string name;

		if (getifaddrs(&ifs) != 0)
			return "";
		for (ifaddrs* i = ifs; i; i = i->ifa_next) {
			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
				continue;
			char buf[INET_ADDRSTRLEN];
			auto* a = (sockaddr_in*)i->ifa_addr;
			if (inet_ntop(AF_INET, &a->sin_addr, buf, sizeof(buf)) && ip == buf) {
				name = i->ifa_name;
				break;
			}
		}
		freeifaddrs(ifs);
		if (name.empty() || name.find('/') != std::string::npos)
			return "";
		std::ifstream f("/sys/class/net/" + name + "/address");
		std::string mac, out;
		std::getline(f, mac);
		for (char c : mac)
			if (std::isxdigit((unsigned char)c))
				out += (char)std::tolower((unsigned char)c);
		return out.size() == 12 && out != "000000000000" ? out : "";
	}

	/* the address of ours a host reaches us on: the route to it */
	static std::string local_ip_to(const sockaddr_in& peer)
	{
		int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		std::string out;

		if (fd < 0)
			return out;
		sockaddr_in to = peer;
		if (to.sin_port == 0)
			to.sin_port = htons(9);
		if (::connect(fd, (sockaddr*)&to, sizeof(to)) == 0) {
			sockaddr_in me{};
			socklen_t len = sizeof(me);
			char buf[INET_ADDRSTRLEN];
			if (::getsockname(fd, (sockaddr*)&me, &len) == 0 &&
			    inet_ntop(AF_INET, &me.sin_addr, buf, sizeof(buf)))
				out = buf;
		}
		::close(fd);
		return out;
	}

	std::string our_ip(const sockaddr_in& peer)
	{
		std::string ip;
		{
			std::lock_guard<std::mutex> lk(mtx);
			ip = cfg.ip;
		}
		if (ip.empty())
			ip = local_ip_to(peer);
		if (mac12 == "000000000000") {
			std::string m = mac_of(ip);
			if (!m.empty())
				mac12 = m;
		}
		return ip;
	}

	/* --- SSDP --- */

	void ssdp_answer()
	{
		char buf[2048];
		sockaddr_in from{};
		socklen_t len = sizeof(from);
		ssize_t n = ::recvfrom(ssdp_fd, buf, sizeof(buf) - 1, 0, (sockaddr*)&from, &len);

		if (n <= 0)
			return;
		std::string msg = lower(std::string(buf, (size_t)n));
		if (msg.rfind("m-search", 0) != 0)
			return;
		bool all = msg.find("ssdp:all") != std::string::npos;
		bool root = all || msg.find("upnp:rootdevice") != std::string::npos;
		bool basic = all || msg.find("urn:schemas-upnp-org:device:basic:1") != std::string::npos;
		if (!root && !basic)
			return;
		std::string ip = our_ip(from);
		if (ip.empty())
			return;
		int port;
		{
			std::lock_guard<std::mutex> lk(mtx);
			port = cfg.port;
			searches++;
			char peer[INET_ADDRSTRLEN] = "?";
			inet_ntop(AF_INET, &from.sin_addr, peer, sizeof(peer));
			last_search = std::format("{} from {}", now_text(), peer);
		}
		std::string head = std::format("HTTP/1.1 200 OK\r\nHOST: {}:1900\r\n"
			"CACHE-CONTROL: max-age=100\r\nEXT:\r\n"
			"LOCATION: http://{}:{}/description.xml\r\n"
			"SERVER: Linux/3.14.0 UPnP/1.0 IpBridge/1.24.0\r\n"
			"hue-bridgeid: {}\r\n", SSDP_GROUP, ip, port, bridge_id());
		std::vector<std::string> answers;
		if (root)
			answers.push_back(head + std::format("ST: upnp:rootdevice\r\nUSN: uuid:{}::upnp:rootdevice\r\n\r\n", uuid()));
		if (all)
			answers.push_back(head + std::format("ST: uuid:{}\r\nUSN: uuid:{}\r\n\r\n", uuid(), uuid()));
		if (basic)
			answers.push_back(head + std::format("ST: urn:schemas-upnp-org:device:basic:1\r\nUSN: uuid:{}\r\n\r\n", uuid()));
		for (const auto& a : answers)
			::sendto(ssdp_fd, a.data(), a.size(), MSG_NOSIGNAL, (sockaddr*)&from, len);
	}

	/* --- HTTP --- */

	static std::string response(int code, const char* reason, const char* type, const std::string& body)
	{
		return std::format("HTTP/1.1 {} {}\r\nContent-Type: {}\r\nContent-Length: {}\r\n"
			"Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n{}",
			code, reason, type, body.size(), body);
	}

	static std::string json_reply(const json& j)
	{
		return response(200, "OK", "application/json", j.dump());
	}

	static bool read_request(int fd, Request& req)
	{
		std::string data;
		char buf[4096];
		size_t head_end;

		while ((head_end = data.find("\r\n\r\n")) == std::string::npos) {
			if (data.size() > MAX_REQUEST)
				return false;
			ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0)
				return false;
			data.append(buf, (size_t)n);
		}
		std::istringstream head(data.substr(0, head_end));
		std::string line, version;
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
			size_t v = line.find_first_not_of(' ', c + 1);
			req.headers[lower(line.substr(0, c))] = v == std::string::npos ? "" : line.substr(v);
		}
		size_t len = 0;
		auto it = req.headers.find("content-length");
		if (it != req.headers.end())
			len = std::strtoul(it->second.c_str(), nullptr, 10);
		if (len > MAX_REQUEST)
			return false;
		req.body = data.substr(head_end + 4);
		while (req.body.size() < len) {
			ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0)
				return false;
			req.body.append(buf, (size_t)n);
		}
		req.body.resize(len);
		size_t q = req.path.find('?');
		if (q != std::string::npos)
			req.path.erase(q);
		return true;
	}

	std::string description(const std::string& ip, int port) const
	{
		return std::format(
			"<?xml version=\"1.0\"?>\n"
			"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
			"<specVersion><major>1</major><minor>0</minor></specVersion>\n"
			"<URLBase>http://{0}:{1}/</URLBase>\n"
			"<device>\n"
			"<deviceType>urn:schemas-upnp-org:device:Basic:1</deviceType>\n"
			"<friendlyName>in10d ({0})</friendlyName>\n"
			"<manufacturer>Royal Philips Electronics</manufacturer>\n"
			"<manufacturerURL>http://www.philips.com</manufacturerURL>\n"
			"<modelDescription>Philips hue Personal Wireless Lighting</modelDescription>\n"
			"<modelName>Philips hue bridge 2012</modelName>\n"
			"<modelNumber>929000226503</modelNumber>\n"
			"<serialNumber>{2}</serialNumber>\n"
			"<UDN>uuid:{3}</UDN>\n"
			"</device>\n"
			"</root>\n", ip, port, mac12, uuid());
	}

	/* the parts of the path after /api: ["<user>", "lights", "<id>", "state"] */
	static std::vector<std::string> split(const std::string& path)
	{
		std::vector<std::string> out;
		std::string part;
		std::istringstream in(path);

		while (std::getline(in, part, '/'))
			if (!part.empty())
				out.push_back(part);
		return out;
	}

	std::string handle(const Request& req, const sockaddr_in& peer)
	{
		std::string ip = our_ip(peer);
		int port;
		{
			std::lock_guard<std::mutex> lk(mtx);
			port = cfg.port;
			requests++;
			last_request = std::format("{} {} {}", now_text(), req.method, req.path);
		}
		if (req.method == "GET" && (req.path == "/description.xml" || req.path == "/"))
			return response(200, "OK", "text/xml", description(ip, port));
		auto p = split(req.path);
		if (p.empty() || p[0] != "api")
			return response(404, "Not Found", "text/plain", "Not Found\n");
		// pairing: any user name is fine, there is no link button to press
		if (p.size() == 1 && req.method == "POST")
			return json_reply(json::array({ { { "success", { { "username", "in10d" } } } } }));
		if (p.size() == 1)
			return json_reply(error_json(1, "/", "unauthorized user"));
		if (p.size() == 2 && req.method == "GET")
			return json_reply(json{ { "lights", lights_json() }, { "groups", json::object() },
				{ "config", config_json(ip) }, { "schedules", json::object() },
				{ "scenes", json::object() }, { "rules", json::object() },
				{ "sensors", json::object() }, { "resourcelinks", json::object() } });
		if (p.size() == 3 && p[2] == "config")
			return json_reply(config_json(ip));
		if (p.size() == 3 && p[2] == "groups")
			return json_reply(json::object());
		if (p.size() == 3 && p[2] == "lights" && req.method == "GET")
			return json_reply(lights_json());
		if (p.size() == 4 && p[2] == "lights" && req.method == "GET") {
			for (const auto& l : lights())
				if (l.id == p[3])
					return json_reply(light_json(l));
			return json_reply(error_json(3, "/lights/" + p[3],
				"resource, /lights/" + p[3] + ", not available"));
		}
		if (p.size() == 5 && p[2] == "lights" && p[4] == "state" && req.method == "PUT")
			return json_reply(set_state(p[3], req.body));
		return json_reply(error_json(4, req.path, "method, " + req.method + ", not available for resource"));
	}

	void serve_one()
	{
		sockaddr_in peer{};
		socklen_t len = sizeof(peer);
		int fd = ::accept4(http_fd, (sockaddr*)&peer, &len, SOCK_CLOEXEC);

		if (fd < 0)
			return;
		timeval tv{ RECV_TIMEOUT_S, 0 };
		if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
			::close(fd);
			return;
		}
		Request req;
		if (read_request(fd, req)) {
			std::string out = handle(req, peer);
			size_t done = 0;
			while (done < out.size()) {
				ssize_t n = ::send(fd, out.data() + done, out.size() - done, MSG_NOSIGNAL);
				if (n < 0 && errno == EINTR)
					continue;
				if (n <= 0)
					break;
				done += (size_t)n;
			}
		}
		::shutdown(fd, SHUT_WR);
		::close(fd);
	}

	void run()
	{
		while (!stop) {
			pollfd fds[3] = { { http_fd, POLLIN, 0 }, { ssdp_fd, POLLIN, 0 }, { wake[0], POLLIN, 0 } };
			int n = ::poll(fds, 3, 1000);
			if (stop)
				break;
			if (n <= 0)
				continue;
			if (fds[1].revents & POLLIN)
				ssdp_answer();
			if (fds[0].revents & POLLIN)
				serve_one();
		}
	}

	/* --- sockets --- */

	int open_http(int port)
	{
		int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		int one = 1;

		if (fd < 0)
			return -1;
		if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
			logger->warn(std::format("hue: SO_REUSEADDR: {}", std::strerror(errno)));
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_ANY);
		a.sin_port = htons((uint16_t)port);
		if (::bind(fd, (sockaddr*)&a, sizeof(a)) != 0 || ::listen(fd, 8) != 0) {
			logger->error(std::format("hue: cannot listen on port {}: {}", port, std::strerror(errno)));
			::close(fd);
			return -1;
		}
		return fd;
	}

	int open_ssdp(int port)
	{
		int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		int one = 1;

		if (fd < 0)
			return -1;
		// other SSDP listeners on the board (ioBroker, minidlna) share it
		if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
			logger->warn(std::format("hue: SO_REUSEADDR: {}", std::strerror(errno)));
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_ANY);
		a.sin_port = htons((uint16_t)port);
		if (::bind(fd, (sockaddr*)&a, sizeof(a)) != 0) {
			logger->error(std::format("hue: cannot bind SSDP port {}: {}", port, std::strerror(errno)));
			::close(fd);
			return -1;
		}
		ip_mreq m{};
		inet_pton(AF_INET, SSDP_GROUP, &m.imr_multiaddr);
		m.imr_interface.s_addr = htonl(INADDR_ANY);
		// without the group only searches sent to us directly are seen
		if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof(m)) != 0)
			logger->warn(std::format("hue: cannot join {}: {}", SSDP_GROUP, std::strerror(errno)));
		return fd;
	}

	void start()
	{
		int port, sport;
		{
			std::lock_guard<std::mutex> lk(mtx);
			port = cfg.port;
			sport = cfg.ssdp_port;
		}
		http_fd = open_http(port);
		if (http_fd < 0)
			return;
		ssdp_fd = open_ssdp(sport);
		if (ssdp_fd < 0 || ::pipe2(wake, O_CLOEXEC) != 0) {
			::close(http_fd);
			if (ssdp_fd >= 0)
				::close(ssdp_fd);
			http_fd = ssdp_fd = -1;
			return;
		}
		stop = false;
		worker = std::thread([this] { run(); });
		logger->info(std::format("hue: bridge on port {}, SSDP on {}", port, sport));
	}

	void stop_all()
	{
		if (!worker.joinable())
			return;
		stop = true;
		if (::write(wake[1], "x", 1) < 0) {
			// the poll times out within a second anyway
		}
		worker.join();
		::close(http_fd);
		::close(ssdp_fd);
		::close(wake[0]);
		::close(wake[1]);
		http_fd = ssdp_fd = wake[0] = wake[1] = -1;
	}

	std::string status_text()
	{
		std::string t;
		for (const auto& l : lights())
			t += std::format("{} {} \"{}\" {}{}\n", l.id, l.key, l.name, l.on ? "on" : "off",
				l.pwm ? std::format(" bri {}", l.bri) : "");
		std::lock_guard<std::mutex> lk(mtx);
		t += std::format("searches {}{}\nrequests {}{}\nswitched {}\nrunning {}\n",
			searches, last_search.empty() ? "" : ", last " + last_search,
			requests, last_request.empty() ? "" : ", last " + last_request,
			switched, worker.joinable() ? "yes" : "no");
		return t;
	}

public:
	void info() override
	{
		std::cout << "Hue Version 1.0" << std::endl;
	}

	void init(ILogger* logger, IDevices* devices) override
	{
		this->logger = logger;
		this->devices = devices;
		if (files)
			files->file_add(this, STATUS_FILE, 4096);
		// the server starts with the config, see config_set()
	}

	void exit() override
	{
		stop_all();
		logger = nullptr;
		devices = nullptr;
	}

	json options_schema() const override
	{
		return json{
			{ "port", { { "default", 80 }, { "type", "number" }, { "web", false },
				{ "doc", "the HTTP port; an Echo only looks at 80" } } },
			{ "ssdp_port", { { "default", 1900 }, { "type", "number" }, { "web", false },
				{ "doc", "the discovery port (UDP)" } } },
			{ "ip", { { "default", "" }, { "type", "string" },
				{ "doc", "the address told the Echo, the one its search came on when empty" } } },
			{ "roles", { { "default", { "light" } }, { "type", "json" },
				{ "doc", "the roles of the outputs offered, [\"light\", \"socket\"]" } } },
			{ "exclude", { { "default", json::array() }, { "type", "json" },
				{ "doc", "pins left out, [\"29.0200FDFF6677F8/0\"]" } } },
			{ "names", { { "default", json::object() }, { "type", "json" },
				{ "doc", "other names for Alexa, {\"29.0501FAFE66779D/1\": \"Fernseher\"}" } } },
		};
	}

	json config_get() const override
	{
		std::lock_guard<std::mutex> lk(mtx);
		json roles = json::array();
		for (auto r : cfg.roles)
			roles.push_back(pin_role_str(r));
		return json{ { "port", cfg.port }, { "ssdp_port", cfg.ssdp_port }, { "ip", cfg.ip },
			{ "roles", roles }, { "exclude", cfg.exclude }, { "names", cfg.names } };
	}

	void config_set(const json& j) override
	{
		Config c;

		if (j.is_object()) {
			auto num = [&](const char* k, int& v) {
				auto it = j.find(k);
				if (it != j.end() && it->is_number_integer() && it->get<int>() > 0 && it->get<int>() < 65536)
					v = it->get<int>();
			};
			num("port", c.port);
			num("ssdp_port", c.ssdp_port);
			auto ip = j.find("ip");
			if (ip != j.end() && ip->is_string())
				c.ip = ip->get<std::string>();
			auto roles = j.find("roles");
			if (roles != j.end() && roles->is_array()) {
				c.roles.clear();
				for (const auto& r : *roles) {
					auto role = r.is_string() ? pin_role_parse(r.get<std::string>()) : std::nullopt;
					if (role && *role != PinRole::none)
						c.roles.push_back(*role);
					else if (logger)
						logger->warn(std::format("hue: unknown role {}", r.dump()));
				}
			}
			auto ex = j.find("exclude");
			if (ex != j.end() && ex->is_array())
				for (const auto& e : *ex)
					if (e.is_string())
						c.exclude.insert(e.get<std::string>());
			auto names = j.find("names");
			if (names != j.end() && names->is_object())
				for (const auto& [k, v] : names->items())
					if (v.is_string() && !v.get<std::string>().empty())
						c.names[k] = v.get<std::string>();
		}
		{
			std::lock_guard<std::mutex> lk(mtx);
			bool same = worker.joinable() && c.port == cfg.port && c.ssdp_port == cfg.ssdp_port;
			cfg = std::move(c);
			if (same)
				return;
		}
		stop_all();
		start();
	}

	int fs_read(const string& path, char* buf, size_t size) override
	{
		if (path != STATUS_FILE)
			return -ENOENT;
		std::string t = status_text();
		size_t n = std::min(size, t.size());
		std::memcpy(buf, t.data(), n);
		return (int)n;
	}

	int action(const ActionEvent& ev) override
	{
		(void)ev;
		return 0;
	}
};

extern "C" Plugin* create_plugin() {
	return new Hue();
}

extern "C" void destroy_plugin(Plugin* p) {
	delete p;
}
