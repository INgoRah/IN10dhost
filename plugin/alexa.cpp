/*
 * alexa - lets the Echos speak, announce and set their volume, over the
 * (unofficial) web API of the Alexa app, as ioBroker.alexa2 does with
 * alexa-remote2. Needs the internet and an Amazon account; switching
 * lights by voice does not (see the hue plugin).
 *
 *   echo "Essen ist fertig" > /mnt/1wire/alexa/say             default Echo
 *   echo "Küche: Essen ist fertig" > /mnt/1wire/alexa/say      that Echo
 *   echo "Die Haustür ist offen" > /mnt/1wire/alexa/announce   all Echos
 *   echo "Küche: 40" > /mnt/1wire/alexa/volume
 *
 * Login, once: Amazon asks for a password and a second factor, no
 * program can do that by itself.
 *   1. cat /mnt/1wire/alexa/login - a URL to open in a browser
 *   2. log in there; it ends on a page "not found" or blank, at an
 *      address starting with https://www.amazon.com/ap/maplanding?...
 *   3. copy that whole address from the address bar and write it:
 *      echo '<address>' > /mnt/1wire/alexa/login
 * The plugin registers itself as a device of the account (it shows up
 * in the Amazon account as "in10d") and keeps a refresh token in
 * state_file; from that it gets the session cookies, anew every 4 days.
 * Logging out: remove the device in the Amazon account, delete the file.
 *
 * Config (plugins/alexa in in10d.json), all optional:
 *   device      the Echo of alexa/say without a name, its name as in the
 *               Alexa app; without it the first Echo
 *   domain      "amazon.de", the account's Amazon site
 *   language    "de-DE"
 *   state_file  "/opt/lib/in10dfs/alexa.json", the login (secret!)
 *
 * Files:
 *   alexa/login     the login URL, or whether logged in; the address
 *                   after the login is written here
 *   alexa/say       text, "<Echo>: text" for another than the default
 *   alexa/announce  text, on all Echos (with the chime)
 *   alexa/volume    0..100, "<Echo>: 40"
 *   status/alexa    the login, the Echos, what was sent
 *
 * A text is spoken in parts of at most 250 characters (Amazon's limit).
 * Nothing here may throw (see the web plugin); json is parsed without
 * exceptions and dumped with invalid UTF-8 replaced.
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <regex>
#include <sstream>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <curl/curl.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include "plugin.h"

namespace {

constexpr const char* LOGIN_FILE = "alexa/login";
constexpr const char* SAY_FILE = "alexa/say";
constexpr const char* ANNOUNCE_FILE = "alexa/announce";
constexpr const char* VOLUME_FILE = "alexa/volume";
constexpr const char* STATUS_FILE = "status/alexa";
// what the app calls itself, as alexa-cookie2 does
constexpr const char* APP_VERSION = "2.2.651540.0";
constexpr const char* API_UA = "AmazonWebView/Amazon Alexa/2.2.651540.0/iOS/18.3.1/iPhone";
constexpr const char* WEB_UA = "AppleWebKit PitanguiBridge/2.2.595606.0-[HARDWARE=iPhone14_7]"
	"[SOFTWARE=17.4.1][DEVICE=iPhone] in10d";
constexpr const char* APP_NAME = "in10d";
constexpr size_t MAX_SPEAK = 250;
constexpr size_t MAX_QUEUE = 20;
// the cookies are good for 14 days; anew after 4, as alexa-remote2
constexpr auto SESSION_AGE = std::chrono::hours(4 * 24);
constexpr auto DEVICES_AGE = std::chrono::hours(1);
constexpr auto RETRY_AFTER = std::chrono::minutes(5);

std::string dump(const json& j)
{
	return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::string str(const json& j, const char* key)
{
	if (!j.is_object())
		return "";
	auto it = j.find(key);
	return it != j.end() && it->is_string() ? it->get<std::string>() : "";
}

const json* path(const json& j, std::initializer_list<const char*> keys)
{
	const json* p = &j;
	for (const char* k : keys) {
		if (!p->is_object())
			return nullptr;
		auto it = p->find(k);
		if (it == p->end())
			return nullptr;
		p = &*it;
	}
	return p;
}

std::string url_encode(const std::string& s)
{
	std::string out;
	for (unsigned char c : s) {
		if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
			out += (char)c;
		else
			out += std::format("%{:02X}", c);
	}
	return out;
}

std::string url_decode(const std::string& s)
{
	std::string out;
	for (size_t i = 0; i < s.size(); i++) {
		if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) &&
		    std::isxdigit((unsigned char)s[i + 2])) {
			out += (char)std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16);
			i += 2;
		} else
			out += s[i] == '+' ? ' ' : s[i];
	}
	return out;
}

std::string form(const std::vector<std::pair<std::string, std::string>>& fields)
{
	std::string out;
	for (const auto& [k, v] : fields)
		out += (out.empty() ? "" : "&") + url_encode(k) + "=" + url_encode(v);
	return out;
}

std::string base64(const unsigned char* p, size_t n, bool url)
{
	static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	size_t i = 0;
	for (; i + 2 < n; i += 3) {
		uint32_t v = p[i] << 16 | p[i + 1] << 8 | p[i + 2];
		for (int s = 18; s >= 0; s -= 6)
			out += tbl[v >> s & 63];
	}
	if (i + 1 == n) {
		uint32_t v = p[i] << 16;
		out += tbl[v >> 18 & 63];
		out += tbl[v >> 12 & 63];
		out += "==";
	} else if (i + 2 == n) {
		uint32_t v = p[i] << 16 | p[i + 1] << 8;
		out += tbl[v >> 18 & 63];
		out += tbl[v >> 12 & 63];
		out += tbl[v >> 6 & 63];
		out += '=';
	}
	if (url) {
		std::replace(out.begin(), out.end(), '+', '-');
		std::replace(out.begin(), out.end(), '/', '_');
		out.erase(std::remove(out.begin(), out.end(), '='), out.end());
	}
	return out;
}

std::vector<unsigned char> random_bytes(size_t n)
{
	std::vector<unsigned char> b(n);
	if (RAND_bytes(b.data(), (int)n) != 1) {
		// never without: a fixed value would be guessable
		std::ifstream f("/dev/urandom", std::ios::binary);
		f.read((char*)b.data(), (std::streamsize)n);
	}
	return b;
}

std::string sha256_b64url(const std::string& s)
{
	unsigned char md[EVP_MAX_MD_SIZE];
	unsigned int len = 0;
	if (EVP_Digest(s.data(), s.size(), md, &len, EVP_sha256(), nullptr) != 1)
		return "";
	return base64(md, len, true);
}

std::string hex(const unsigned char* p, size_t n, bool upper)
{
	std::string out;
	for (size_t i = 0; i < n; i++)
		out += std::format("{:02x}", p[i]);
	if (upper)
		std::transform(out.begin(), out.end(), out.begin(), ::toupper);
	return out;
}

std::string lower(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
	return s;
}

std::string trim(const std::string& s)
{
	size_t a = s.find_first_not_of(" \t\r\n");
	size_t b = s.find_last_not_of(" \t\r\n");
	return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

struct Resp {
	long code = 0;
	std::string body;
	std::vector<std::pair<std::string, std::string>> cookies;
};

size_t on_body(char* p, size_t size, size_t n, void* ud)
{
	auto* r = (Resp*)ud;
	if (r->body.size() < 4 * 1024 * 1024)
		r->body.append(p, size * n);
	return size * n;
}

size_t on_header(char* p, size_t size, size_t n, void* ud)
{
	auto* r = (Resp*)ud;
	std::string line(p, size * n);
	if (lower(line.substr(0, 11)) == "set-cookie:") {
		std::string kv = trim(line.substr(11));
		kv = kv.substr(0, kv.find(';'));
		size_t eq = kv.find('=');
		if (eq != std::string::npos && eq > 0)
			r->cookies.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
	}
	return size * n;
}

struct Echo {
	std::string name;
	std::string serial;
	std::string type;
	std::string customer;
	std::string family;
};

struct Command {
	enum Kind { SAY, ANNOUNCE, VOLUME } kind;
	std::string text;
};

struct Config {
	std::string device;
	std::string domain = "amazon.de";
	std::string language = "de-DE";
	std::string state_file = "/opt/lib/in10dfs/alexa.json";
	// for the tests only: other servers than Amazon's
	std::string url_www, url_alexa, url_api, url_login;
};

} // namespace

class Alexa : public Plugin {
private:
	ILogger* logger = nullptr;

	mutable std::mutex mtx; // everything below, but the worker's own
	std::condition_variable cv;
	Config cfg;
	std::deque<Command> queue;
	// the login in progress: the address written to alexa/login
	std::string login_answer;
	// for status/alexa, set by the worker
	std::vector<Echo> echos;
	bool logged_in = false, session_ok = false;
	std::string pending_url, last_error, last_sent;
	unsigned sent = 0, failed = 0;

	std::thread worker;
	std::atomic<bool> stop{false};
	bool curl_ready = false;

	// the worker's own
	struct Auth {
		std::string refresh_token, device_id, serial, verifier;
	} auth;
	std::map<std::string, std::string> jar;
	std::string csrf;
	std::chrono::steady_clock::time_point session_at{}, devices_at{}, retry_at{};

	Config conf() const
	{
		std::lock_guard<std::mutex> lk(mtx);
		return cfg;
	}

	std::string url(const std::string& which) const
	{
		Config c = conf();
		if (which == "www")
			return c.url_www.empty() ? "https://www." + c.domain : c.url_www;
		if (which == "alexa")
			return c.url_alexa.empty() ? "https://alexa." + c.domain : c.url_alexa;
		if (which == "login")
			return c.url_login.empty() ? "https://www.amazon.com" : c.url_login;
		return c.url_api.empty() ? "https://api.amazon.com" : c.url_api;
	}

	void error(const std::string& e)
	{
		if (logger)
			logger->warn("alexa: " + e);
		std::lock_guard<std::mutex> lk(mtx);
		last_error = std::format("{} {}", now_text(), e);
	}

	static std::string now_text()
	{
		std::time_t t = std::time(nullptr);
		std::tm tm{};
		localtime_r(&t, &tm);
		char buf[32];
		std::strftime(buf, sizeof(buf), "%d.%m. %H:%M", &tm);
		return buf;
	}

	/* --- HTTP --- */

	bool http(const std::string& method, const std::string& u, std::vector<std::string> headers,
		const std::string& body, Resp& r)
	{
		CURL* c = curl_easy_init();
		if (!c) {
			error("curl_easy_init failed");
			return false;
		}
		char errbuf[CURL_ERROR_SIZE] = "";
		curl_slist* hl = nullptr;
		for (const auto& h : headers)
			hl = curl_slist_append(hl, h.c_str());
		bool ok = curl_easy_setopt(c, CURLOPT_URL, u.c_str()) == CURLE_OK &&
			curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method.c_str()) == CURLE_OK &&
			curl_easy_setopt(c, CURLOPT_HTTPHEADER, hl) == CURLE_OK &&
			curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body) == CURLE_OK &&
			curl_easy_setopt(c, CURLOPT_WRITEDATA, &r) == CURLE_OK &&
			curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, on_header) == CURLE_OK &&
			curl_easy_setopt(c, CURLOPT_HEADERDATA, &r) == CURLE_OK &&
			curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf) == CURLE_OK &&
			curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L) == CURLE_OK &&
			curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
			curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "") == CURLE_OK;
		if (ok && method != "GET")
			ok = curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str()) == CURLE_OK &&
				curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)body.size()) == CURLE_OK;
		CURLcode rc = ok ? curl_easy_perform(c) : CURLE_FAILED_INIT;
		if (rc == CURLE_OK)
			rc = curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.code);
		curl_slist_free_all(hl);
		curl_easy_cleanup(c);
		if (rc != CURLE_OK) {
			error(std::format("{} {}: {}", method, u, errbuf[0] ? errbuf : curl_easy_strerror(rc)));
			return false;
		}
		return true;
	}

	std::string cookie_header() const
	{
		std::string s;
		for (const auto& [k, v] : jar)
			s += (s.empty() ? "" : "; ") + k + "=" + v;
		return s;
	}

	/* --- the login --- */

	bool load_auth()
	{
		std::ifstream f(conf().state_file);
		if (!f)
			return false;
		std::stringstream ss;
		ss << f.rdbuf();
		json j = json::parse(ss.str(), nullptr, false);
		auth.refresh_token = str(j, "refresh_token");
		auth.device_id = str(j, "device_id");
		auth.serial = str(j, "serial");
		auth.verifier = str(j, "verifier");
		return !auth.refresh_token.empty();
	}

	void save_auth()
	{
		std::string file = conf().state_file;
		json j{ { "refresh_token", auth.refresh_token }, { "device_id", auth.device_id },
			{ "serial", auth.serial }, { "verifier", auth.verifier } };
		std::string tmp = file + ".tmp";
		int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		if (fd < 0) {
			error(std::format("cannot write {}: {}", tmp, std::strerror(errno)));
			return;
		}
		std::string s = dump(j);
		bool ok = ::write(fd, s.data(), s.size()) == (ssize_t)s.size();
		ok = ::fsync(fd) == 0 && ok;
		::close(fd);
		if (!ok || std::rename(tmp.c_str(), file.c_str()) != 0)
			error(std::format("cannot write {}", file));
	}

	/* a new login: the device id, the PKCE verifier, the URL to open */
	std::string new_login()
	{
		auto id = random_bytes(16);
		std::string up = hex(id.data(), id.size(), true);
		// the hex of the upper case hex string, and "#A2IVLV5VM2W81"
		auth.device_id = hex((const unsigned char*)up.data(), up.size(), false) +
			"23413249564c5635564d32573831";
		auto v = random_bytes(32);
		auth.verifier = base64(v.data(), v.size(), true);
		auth.refresh_token.clear();
		save_auth();
		std::string base = url("login");
		std::string host = base.substr(base.find("//") + 2);
		std::string lang = conf().language;
		std::replace(lang.begin(), lang.end(), '-', '_');
		return base + "/ap/signin?openid.return_to=" + url_encode(base + "/ap/maplanding") +
			"&openid.assoc_handle=amzn_dp_project_dee_ios"
			"&openid.identity=" + url_encode("http://specs.openid.net/auth/2.0/identifier_select") +
			"&pageId=amzn_dp_project_dee_ios&accountStatusPolicy=P1"
			"&openid.claimed_id=" + url_encode("http://specs.openid.net/auth/2.0/identifier_select") +
			"&openid.mode=checkid_setup"
			"&openid.ns.oa2=" + url_encode("http://" + host + "/ap/ext/oauth/2") +
			"&openid.oa2.client_id=" + url_encode("device:" + auth.device_id) +
			"&openid.ns.pape=" + url_encode("http://specs.openid.net/extensions/pape/1.0") +
			"&openid.oa2.response_type=code"
			"&openid.ns=" + url_encode("http://specs.openid.net/auth/2.0") +
			"&openid.pape.max_auth_age=0&openid.oa2.scope=device_auth_access"
			"&openid.oa2.code_challenge_method=S256"
			"&openid.oa2.code_challenge=" + sha256_b64url(auth.verifier) +
			"&language=" + lang;
	}

	/* the address after the login: register as a device of the account */
	void do_register(const std::string& answer)
	{
		std::smatch m;
		static const std::regex code_re("openid\\.oa2\\.authorization_code=([^&\\s]+)");
		if (!std::regex_search(answer, m, code_re)) {
			error("login: no authorization_code in the address written to alexa/login");
			return;
		}
		if (auth.device_id.empty() || auth.verifier.empty()) {
			error("login: read alexa/login first, for the URL to log in with");
			return;
		}
		auto s = random_bytes(16);
		auth.serial = hex(s.data(), s.size(), false);
		auto frc = random_bytes(313);
		std::string api = url("api");
		std::string host = api.substr(api.find("//") + 2);
		json body{
			{ "requested_extensions", { "device_info", "customer_info" } },
			{ "cookies", { { "website_cookies", json::array() }, { "domain", ".amazon.com" } } },
			{ "registration_data", { { "domain", "Device" }, { "app_version", APP_VERSION },
				{ "device_type", "A2IVLV5VM2W81" },
				{ "device_name", std::string("%FIRST_NAME%'s%DUPE_STRATEGY_1ST%") + APP_NAME },
				{ "os_version", "18.3.1" }, { "device_serial", auth.serial },
				{ "device_model", "iPhone" }, { "app_name", APP_NAME },
				{ "software_version", "1" } } },
			{ "auth_data", { { "client_id", auth.device_id },
				{ "authorization_code", url_decode(m[1].str()) },
				{ "code_verifier", auth.verifier }, { "code_algorithm", "SHA-256" },
				{ "client_domain", "DeviceLegacy" } } },
			{ "user_context_map", { { "frc", base64(frc.data(), frc.size(), false) } } },
			{ "requested_token_type", { "bearer", "mac_dms", "website_cookies" } },
		};
		Resp r;
		if (!http("POST", api + "/auth/register", { std::string("User-Agent: ") + API_UA,
				"Content-Type: application/json", "Accept: application/json",
				"x-amzn-identity-auth-domain: " + host }, dump(body), r))
			return;
		json j = json::parse(r.body, nullptr, false);
		const json* tok = path(j, { "response", "success", "tokens", "bearer", "refresh_token" });
		if (r.code != 200 || !tok || !tok->is_string()) {
			error(std::format("login: register failed ({}): {}", r.code, r.body.substr(0, 300)));
			return;
		}
		auth.refresh_token = tok->get<std::string>();
		auth.verifier.clear();
		save_auth();
		session_at = {};
		{
			std::lock_guard<std::mutex> lk(mtx);
			logged_in = true;
			pending_url.clear();
			last_error.clear();
		}
		if (logger)
			logger->info("alexa: logged in");
	}

	/* the refresh token to cookies, and the csrf of the Alexa site */
	bool new_session()
	{
		Config c = conf();
		jar.clear();
		csrf.clear();
		Resp r;
		std::string www = url("www");
		if (!http("POST", www + "/ap/exchangetoken/cookies", { std::string("User-Agent: ") + API_UA,
				"Content-Type: application/x-www-form-urlencoded", "Accept: */*",
				"x-amzn-identity-auth-domain: api." + c.domain },
				form({ { "di.os.name", "iOS" }, { "app_version", APP_VERSION },
					{ "domain", "." + c.domain }, { "source_token", auth.refresh_token },
					{ "requested_token_type", "auth_cookies" },
					{ "source_token_type", "refresh_token" }, { "di.hw.version", "iPhone" },
					{ "di.sdk.version", "6.12.4" }, { "app_name", APP_NAME },
					{ "di.os.version", "16.6" } }), r))
			return false;
		json j = json::parse(r.body, nullptr, false);
		const json* list = path(j, { "response", "tokens", "cookies" });
		if (list && list->is_object()) {
			auto it = list->find("." + c.domain);
			list = it != list->end() ? &*it : nullptr;
		}
		if (r.code != 200 || !list || !list->is_array()) {
			error(std::format("session: no cookies ({}): {}", r.code, r.body.substr(0, 300)));
			return false;
		}
		for (const auto& ck : *list)
			if (!str(ck, "Name").empty())
				jar[str(ck, "Name")] = str(ck, "Value");
		// the csrf comes as a cookie of one of these
		std::string alexa = url("alexa");
		for (const char* p : { "/api/language", "/spa/index.html", "/api/devices-v2/device?cached=false",
				"/templates/oobe/d-device-pick.handlebars", "/api/strings" }) {
			Resp q;
			if (!http("GET", alexa + p, { std::string("User-Agent: ") + WEB_UA, "Accept: */*", "DNT: 1",
					"Referer: " + alexa + "/spa/index.html", "Origin: " + alexa,
					"Cookie: " + cookie_header() }, "", q))
				continue;
			for (const auto& [k, v] : q.cookies)
				jar[k] = v;
			if (jar.count("csrf")) {
				csrf = jar["csrf"];
				break;
			}
		}
		if (csrf.empty()) {
			error("session: no csrf from the Alexa site");
			return false;
		}
		session_at = std::chrono::steady_clock::now();
		{
			std::lock_guard<std::mutex> lk(mtx);
			session_ok = true;
		}
		return true;
	}

	std::vector<std::string> api_headers(bool post) const
	{
		std::string alexa = url("alexa");
		std::vector<std::string> h{ std::string("User-Agent: ") + WEB_UA,
			"Accept: application/json; charset=utf-8", "Accept-Language: " + conf().language,
			"Referer: " + alexa + "/spa/index.html", "Origin: " + alexa, "csrf: " + csrf,
			"Cookie: " + cookie_header() };
		if (post)
			h.push_back("Content-Type: application/json; charset=utf-8");
		return h;
	}

	bool load_devices()
	{
		Resp r;
		auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::system_clock::now().time_since_epoch()).count();
		if (!http("GET", url("alexa") + std::format("/api/devices-v2/device?cached=true&_={}", ms),
				api_headers(false), "", r))
			return false;
		json j = json::parse(r.body, nullptr, false);
		const json* list = path(j, { "devices" });
		if (r.code != 200 || !list || !list->is_array()) {
			error(std::format("devices: {} {}", r.code, r.body.substr(0, 200)));
			if (r.code == 401)
				session_at = {};
			return false;
		}
		std::vector<Echo> out;
		for (const auto& d : *list) {
			Echo e{ str(d, "accountName"), str(d, "serialNumber"), str(d, "deviceType"),
				str(d, "deviceOwnerCustomerId"), str(d, "deviceFamily") };
			// Echo, Echo Dot, Echo Show, Echo Studio and the like; not the
			// apps, groups, other speakers
			if (e.family == "ECHO" || e.family == "KNIGHT" || e.family == "ROOK")
				out.push_back(std::move(e));
		}
		devices_at = std::chrono::steady_clock::now();
		std::lock_guard<std::mutex> lk(mtx);
		echos = std::move(out);
		return true;
	}

	/* --- the commands --- */

	/* "Küche: text" for the Echo "Küche", else the default one */
	bool target(const std::string& text, Echo& e, std::string& rest) const
	{
		std::lock_guard<std::mutex> lk(mtx);
		if (echos.empty())
			return false;
		size_t colon = text.find(':');
		if (colon != std::string::npos) {
			std::string name = lower(trim(text.substr(0, colon)));
			for (const auto& x : echos)
				if (lower(x.name) == name) {
					e = x;
					rest = trim(text.substr(colon + 1));
					return true;
				}
		}
		rest = trim(text);
		for (const auto& x : echos)
			if (!cfg.device.empty() && lower(x.name) == lower(cfg.device)) {
				e = x;
				return true;
			}
		e = echos.front();
		return true;
	}

	/* parts of at most 250 characters, cut between words */
	static std::vector<std::string> parts(std::string text, bool comma)
	{
		// "21.5 Grad" is read as "21 Punkt 5" in German
		if (comma)
			text = std::regex_replace(text, std::regex("(\\d)\\.(\\d)"), "$1,$2");
		std::vector<std::string> out;
		while (!text.empty()) {
			if (text.size() <= MAX_SPEAK) {
				out.push_back(text);
				break;
			}
			size_t cut = text.rfind(' ', MAX_SPEAK);
			if (cut == std::string::npos || cut == 0)
				cut = MAX_SPEAK;
			// never in the middle of a UTF-8 character
			while (cut > 0 && ((unsigned char)text[cut] & 0xC0) == 0x80)
				cut--;
			out.push_back(trim(text.substr(0, cut)));
			text = trim(text.substr(cut));
		}
		return out;
	}

	json node(const Echo& e, const char* type, const char* skill, json payload) const
	{
		payload["deviceType"] = e.type;
		payload["deviceSerialNumber"] = e.serial;
		payload["customerId"] = e.customer;
		payload["locale"] = conf().language;
		return json{ { "@type", "com.amazon.alexa.behaviors.model.OpaquePayloadOperationNode" },
			{ "type", type }, { "skillId", skill }, { "operationPayload", payload } };
	}

	bool send_sequence(const json& start)
	{
		json seq{ { "@type", "com.amazon.alexa.behaviors.model.Sequence" }, { "startNode", start } };
		json body{ { "behaviorId", "PREVIEW" }, { "sequenceJson", dump(seq) }, { "status", "ENABLED" } };
		Resp r;
		if (!http("POST", url("alexa") + "/api/behaviors/preview", api_headers(true), dump(body), r))
			return false;
		if (r.code == 401 || r.code == 403)
			session_at = {};
		if (r.code < 200 || r.code >= 300) {
			error(std::format("command: {} {}", r.code, r.body.substr(0, 200)));
			return false;
		}
		return true;
	}

	bool run_command(const Command& cmd)
	{
		bool comma = conf().language.rfind("en", 0) != 0;
		if (cmd.kind == Command::ANNOUNCE) {
			std::vector<Echo> all;
			{
				std::lock_guard<std::mutex> lk(mtx);
				all = echos;
			}
			if (all.empty())
				return false;
			json devs = json::array();
			for (const auto& e : all)
				devs.push_back({ { "deviceSerialNumber", e.serial }, { "deviceTypeId", e.type } });
			std::string text = parts(trim(cmd.text), comma).front();
			json payload{ { "expireAfter", "PT5S" },
				{ "content", json::array({ { { "locale", conf().language },
					{ "display", { { "title", "in10d" }, { "body", text } } },
					{ "speak", { { "type", "text" }, { "value", text } } } } }) },
				{ "target", { { "customerId", all.front().customer }, { "devices", devs } } } };
			json n = node(all.front(), "AlexaAnnouncement", "amzn1.ask.1p.routines.messaging", payload);
			// the announcement goes by target, not by one device
			n["operationPayload"].erase("deviceType");
			n["operationPayload"].erase("deviceSerialNumber");
			n["operationPayload"].erase("locale");
			return send_sequence(n);
		}
		Echo e;
		std::string rest;
		if (!target(cmd.text, e, rest)) {
			error("no Echo known (yet)");
			return false;
		}
		if (cmd.kind == Command::VOLUME) {
			char* end = nullptr;
			long v = std::strtol(rest.c_str(), &end, 10);
			if (end == rest.c_str() || v < 0 || v > 100) {
				error("volume: 0..100, not \"" + rest + "\"");
				return false;
			}
			return send_sequence(node(e, "Alexa.DeviceControls.Volume",
				"amzn1.ask.1p.alexadevicecontrols", json{ { "value", v } }));
		}
		auto list = parts(rest, comma);
		if (list.empty())
			return false;
		if (list.size() == 1)
			return send_sequence(node(e, "Alexa.Speak", "amzn1.ask.1p.saysomething",
				json{ { "textToSpeak", list[0] } }));
		json nodes = json::array();
		for (const auto& p : list)
			nodes.push_back(node(e, "Alexa.Speak", "amzn1.ask.1p.saysomething", json{ { "textToSpeak", p } }));
		return send_sequence(json{ { "@type", "com.amazon.alexa.behaviors.model.SerialNode" },
			{ "nodesToExecute", nodes } });
	}

	/* --- the worker --- */

	void run()
	{
		if (load_auth()) {
			std::lock_guard<std::mutex> lk(mtx);
			logged_in = true;
		}
		// the first round without waiting: a session right after the start
		bool first = true;
		while (!stop) {
			std::string answer;
			std::deque<Command> todo;
			{
				std::unique_lock<std::mutex> lk(mtx);
				if (!first)
					cv.wait_for(lk, std::chrono::seconds(30), [this] {
						return stop || need_url || !login_answer.empty() || !queue.empty();
					});
				first = false;
				if (stop)
					break;
				answer.swap(login_answer);
				todo.swap(queue);
			}
			if (need_url) {
				need_url = false;
				std::string u = new_login();
				std::lock_guard<std::mutex> lk(mtx);
				pending_url = u;
				logged_in = false;
				session_ok = false;
			}
			if (!answer.empty())
				do_register(answer);
			if (auth.refresh_token.empty()) {
				if (!todo.empty()) {
					error("not logged in, see alexa/login");
					std::lock_guard<std::mutex> lk(mtx);
					failed += (unsigned)todo.size();
				}
				continue;
			}
			auto now = std::chrono::steady_clock::now();
			bool stale = session_at == std::chrono::steady_clock::time_point{} || now - session_at > SESSION_AGE;
			if (stale && now >= retry_at) {
				{
					std::lock_guard<std::mutex> lk(mtx);
					session_ok = false;
				}
				if (!new_session() || !load_devices())
					retry_at = now + RETRY_AFTER;
			} else if (!stale && now - devices_at > DEVICES_AGE)
				load_devices();
			for (const auto& cmd : todo) {
				if (stop)
					break;
				bool ok = session_ok_now() && run_command(cmd);
				// the session may have gone: once more with a new one
				if (!ok && session_at == std::chrono::steady_clock::time_point{} && new_session() && load_devices())
					ok = run_command(cmd);
				std::lock_guard<std::mutex> lk(mtx);
				(ok ? sent : failed)++;
				if (ok)
					last_sent = std::format("{} {}", now_text(), cmd.text.substr(0, 80));
			}
		}
	}

	bool session_ok_now() const
	{
		return !csrf.empty() && session_at != std::chrono::steady_clock::time_point{};
	}

	// alexa/login read before a login: a URL is made by the worker
	std::atomic<bool> need_url{false};

	std::string status_text() const
	{
		std::lock_guard<std::mutex> lk(mtx);
		std::string t = std::format("login {}\nsession {}\n", logged_in ? "yes" : "no",
			session_ok ? "ok" : "none");
		for (const auto& e : echos)
			t += std::format("echo \"{}\" {} {}\n", e.name, e.family, e.serial);
		t += std::format("sent {} failed {} queued {}\n", sent, failed, queue.size());
		if (!last_sent.empty())
			t += "last " + last_sent + "\n";
		if (!last_error.empty())
			t += "error " + last_error + "\n";
		return t;
	}

	int queue_command(Command::Kind kind, const char* buf, size_t size)
	{
		std::string text = trim(std::string(buf, size));
		if (text.empty())
			return -EINVAL;
		std::lock_guard<std::mutex> lk(mtx);
		if (queue.size() >= MAX_QUEUE)
			return -EAGAIN;
		queue.push_back({ kind, std::move(text) });
		cv.notify_one();
		return (int)size;
	}

public:
	void info() override
	{
		std::cout << "Alexa Version 1.0" << std::endl;
	}

	void init(ILogger* logger, IDevices* devices) override
	{
		(void)devices;
		this->logger = logger;
		curl_ready = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
		if (!curl_ready) {
			logger->error("alexa: curl_global_init failed, not started");
			return;
		}
		if (files) {
			files->file_add(this, LOGIN_FILE, 4096);
			files->file_add(this, SAY_FILE, 4096);
			files->file_add(this, ANNOUNCE_FILE, 1024);
			files->file_add(this, VOLUME_FILE, 128);
			files->file_add(this, STATUS_FILE, 4096);
		}
		// the worker starts with the config, it has the state file
	}

	void exit() override
	{
		stop = true;
		cv.notify_all();
		if (worker.joinable())
			worker.join();
		if (curl_ready)
			curl_global_cleanup();
		curl_ready = false;
		logger = nullptr;
	}

	json options_schema() const override
	{
		return json{
			{ "device", { { "default", "" }, { "type", "string" },
				{ "doc", "the Echo for alexa/say without one named, the first when empty" } } },
			{ "domain", { { "default", "amazon.de" }, { "type", "string" }, { "doc", "the Amazon site of the account" } } },
			{ "language", { { "default", "de-DE" }, { "type", "string" }, { "doc", "the language of the account" } } },
			{ "state_file", { { "default", "/opt/lib/in10dfs/alexa.json" }, { "type", "string" }, { "web", false },
				{ "doc", "where the login is kept" } } },
		};
	}

	json config_get() const override
	{
		std::lock_guard<std::mutex> lk(mtx);
		json j{ { "device", cfg.device }, { "domain", cfg.domain }, { "language", cfg.language },
			{ "state_file", cfg.state_file } };
		// the test servers only when set
		if (!cfg.url_www.empty())
			j["urls"] = { { "www", cfg.url_www }, { "alexa", cfg.url_alexa },
				{ "api", cfg.url_api }, { "login", cfg.url_login } };
		return j;
	}

	void config_set(const json& j) override
	{
		Config c;
		if (j.is_object()) {
			auto set = [&](const char* k, std::string& v) {
				std::string s = str(j, k);
				if (!s.empty())
					v = s;
			};
			set("device", c.device);
			set("domain", c.domain);
			set("language", c.language);
			set("state_file", c.state_file);
			const json* u = path(j, { "urls" });
			if (u) {
				c.url_www = str(*u, "www");
				c.url_alexa = str(*u, "alexa");
				c.url_api = str(*u, "api");
				c.url_login = str(*u, "login");
			}
		}
		{
			std::lock_guard<std::mutex> lk(mtx);
			cfg = std::move(c);
		}
		if (curl_ready && !worker.joinable()) {
			stop = false;
			worker = std::thread([this] { run(); });
		}
	}

	int fs_read(const string& p, char* buf, size_t size) override
	{
		std::string t;
		if (p == STATUS_FILE)
			t = status_text();
		else if (p == LOGIN_FILE) {
			std::unique_lock<std::mutex> lk(mtx);
			if (logged_in)
				t = "logged in; write \"new\" here to log in again\n";
			else if (!pending_url.empty())
				t = "open this, log in, then write the address you end up on to this file:\n" +
					pending_url + "\n";
			else {
				// the worker makes one, read again in a moment
				need_url = true;
				pending_url = "";
				cv.notify_one();
				lk.unlock();
				for (int i = 0; i < 20; i++) {
					std::this_thread::sleep_for(std::chrono::milliseconds(50));
					std::lock_guard<std::mutex> l2(mtx);
					if (!pending_url.empty()) {
						t = "open this, log in, then write the address you end up on to this file:\n" +
							pending_url + "\n";
						break;
					}
				}
				if (t.empty())
					t = "making a login URL, read again\n";
			}
		} else
			return -ENOENT;
		size_t n = std::min(size, t.size());
		std::memcpy(buf, t.data(), n);
		return (int)n;
	}

	int fs_write(const string& p, const char* buf, size_t size) override
	{
		if (p == SAY_FILE)
			return queue_command(Command::SAY, buf, size);
		if (p == ANNOUNCE_FILE)
			return queue_command(Command::ANNOUNCE, buf, size);
		if (p == VOLUME_FILE)
			return queue_command(Command::VOLUME, buf, size);
		if (p == LOGIN_FILE) {
			std::string text = trim(std::string(buf, size));
			std::lock_guard<std::mutex> lk(mtx);
			if (text == "new") {
				logged_in = false;
				pending_url.clear();
				need_url = true;
			} else if (!text.empty())
				login_answer = text;
			else
				return -EINVAL;
			cv.notify_one();
			return (int)size;
		}
		return -EACCES;
	}

	int action(const ActionEvent& ev) override
	{
		(void)ev;
		return 0;
	}
};

extern "C" Plugin* create_plugin() {
	return new Alexa();
}

extern "C" void destroy_plugin(Plugin* p) {
	delete p;
}
