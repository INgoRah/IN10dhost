/*
 * FRITZ!Box over TR-064: the internet traffic and chosen devices in the
 * home network, polled every few minutes.
 *
 *   "jsengine": { "scripts": [
 *       { "path": "/opt/lib/in10dfs/fritzbox.js",
 *         "options": { "user": "in10d", "password": "...",
 *                      "devices": [ "192.168.178.20", "phone-anna" ] } }
 *   ] }
 *
 * The box needs "Allow access for applications" (Home Network > Network
 * > Network Settings) and a user of its own with the right "FRITZ!Box
 * settings" (System > FRITZ!Box Users). The device list needs FRITZ!OS
 * 7.10 or later.
 *
 * The traffic comes from the box's UPnP status (igddesc.xml, 64 bit
 * counters, no login), "Transmit status information over UPnP" in the
 * same place. Without it from TR-064, whose counters have 32 bits only:
 * still right as long as less than 4 GB go through between two polls.
 *
 * Options, all optional:
 *   url        the box's TR-064 address, "http://fritz.box:49000"
 *   user, password
 *              the box user; without them only what the box answers
 *              without a login
 *   interval   minutes between two polls, 5
 *   users      who has which devices, for presence per person:
 *                { "anna": [ "phone-anna", "watch-anna" ],
 *                  "ingo": [ "S10-von-Ingo", "192.168.178.40" ] }
 *              a device as in devices (and watched, also when devices
 *              does not list it); a user is home while one of them is
 *              present
 *   hold       minutes a device stays present after it was seen last, 15:
 *              an iPhone asleep drops off the WLAN for minutes now and
 *              then and is still at home
 *   holds      a hold of their own for some devices, by entry (case does
 *              not matter): { "TELEFUNKEN-TV": 2 }. For a TV or a PC that
 *              answers a ping while it is on: away hold + one
 *              probe_interval after it went off. For these a probe that
 *              failed also outweighs the box's list, which keeps a
 *              device that is off "active" for minutes
 *   probe_interval
 *              seconds between two probes of the devices, 60; 0 none
 *   probe_ports
 *              the TCP ports a probe tries, [62078] (an iPhone's, it
 *              answers asleep too); see ow.probe()
 *   wlan_on_activity
 *              true: a light switched on, a motion detector or a button
 *              (pins with the role light, motion, button) switches the
 *              WLAN on when it is off, and counts as someone at home
 *              for hold minutes
 *   wlan_off_away
 *              minutes with nobody at home (fritzbox/home 0) after which
 *              the WLAN goes off, 30; 0 never. Only with users set
 *   wlan_off_night
 *              kbit/s: at night (night), when rx_avg15 is below it and
 *              nothing moved for wlan_quiet minutes, the WLAN goes off,
 *              2000; 0 never
 *   night      "23:00-06:00"
 *   wlan_quiet minutes after the WLAN came on, or something moved, before
 *              it is switched off by itself, 30
 *   wlan       the WLANConfiguration services fritzbox/wlan switches,
 *              [1, 2]: 2.4 and 5 GHz. The guest network is the one after
 *              them (3, on a box with a second 5 GHz band 4) and stays
 *              as it is
 *   devices    the devices to watch, by IP address or by name as the box
 *              lists it (Home Network > Network), case does not matter.
 *              Live, from the next poll on:
 *                echo '["192.168.178.20", "phone-anna"]' > \
 *                  /mnt/1wire/settings/plugins/jsengine/fritzbox/options/devices
 *
 * Files (empty until the first answer):
 *   fritzbox/rx_bytes, tx_bytes   received and sent in total (since the
 *                                 box's last connect), bytes
 *   fritzbox/rx_rate, tx_rate     since the poll before, kbit/s
 *   fritzbox/rx_avg15, tx_avg15   over the last 15 minutes, kbit/s
 *   fritzbox/devices/<entry>/active  1 present, 0 away; <entry> as given
 *                                 in devices, e.g. fritzbox/devices/phone-anna
 *   fritzbox/devices/<entry>/seen    when it was seen last, "HH:MM"
 *   fritzbox/devices/<entry>/via     how: box (listed active), icmp or
 *                                 tcp (answered a probe)
 *   fritzbox/devices/<entry>/ip, name, mac   as the box lists it
 *   fritzbox/devices/<entry>/wake  for the devices in the option wake:
 *                                 write 1 to wake it on LAN through the
 *                                 box (X_AVM-DE_WakeOnLANByMACAddress),
 *                                 read "wake sent HH:MM", an error, or
 *                                 "awake"/"asleep". The MAC is the box's,
 *                                 or the one given in the option.
 *   fritzbox/devices/list         every device online now, watched or
 *                                 not: "<ip> <mac> <name>" a line, by
 *                                 address; a watched one only a probe
 *                                 found (another router, a mesh) as
 *                                 "<ip> - <entry>"
 *   fritzbox/home                 1 while anyone is at home (a device of
 *                                 a user present), 0 when all are away
 *   fritzbox/users/<user>/present 1 home, 0 away
 *   fritzbox/users/<user>/since   since when, "HH:MM"
 *   fritzbox/users/home           the users at home, a line each
 *   fritzbox/devices/present      the watched devices present, a line
 *                                 each: "<entry> <via> <seen>"
 *   fritzbox/wlan                 1 while the WLAN is on (one band at
 *                                 least), 0 off; write 1 or 0 (on, off)
 *                                 to switch both bands, one after the
 *                                 other, a band that did not follow asked
 *                                 again; an activity also switches a band
 *                                 that alone is off. Mind a board on
 *                                 WLAN itself: off is off for it too
 *   fritzbox/call                 write a TR-064 call as JSON, read its
 *                                 answer (see below)
 *   status/fritzbox               all of it, when it was polled, errors
 *   web/fritzbox                  cards for the web plugin's page: the
 *                                 network with the WLAN switch, the
 *                                 people, the watched devices
 *
 * Presence: a watched device is there while the box lists it as active
 * or it answers a probe from this board (ow.probe(): an ICMP echo, a TCP
 * connect), at its address in devices or the one the box last had for
 * its name; so also behind another router or a mesh the box does not
 * see. It is away only after hold minutes without either.
 *
 * While the WLAN is off the hold time stands still: whoever was at home
 * when it went off stays at home, phones that left the WLAN with it do
 * not make anyone go.
 *
 * A device that comes or goes is an event, "fritzbox device=<entry>
 * active=1", a user too, "fritzbox user=anna home=1", and the house,
 * "fritzbox home=0" when the last one left, the WLAN switched one as well, "fritzbox wlan=0".
 *
 * Any TR-064 action, e.g. to try one out:
 *   echo '{"service": "urn:dslforum-org:service:WANCommonInterfaceConfig:1",
 *          "action": "GetTotalPacketsReceived", "params": {}}' \
 *       > /mnt/1wire/fritzbox/call
 *   cat /mnt/1wire/fritzbox/call
 *   {"status":200,"NewTotalPacketsReceived":"1234567"}
 *
 * Needs jsengine built with libcurl (ow.http_get(), ow.http_post()).
 */

/* the options, with their defaults, for the settings page and the
   files below settings/plugins/jsengine/fritzbox/options */
var OPTIONS = {
	url: { default: "http://fritz.box:49000", type: "string", doc: "the box's TR-064 address" },
	user: { default: "", type: "string", doc: "the box user, none: only what the box tells without a login" },
	password: { default: "", type: "string", secret: true, doc: "the box user's password" },
	interval: { default: 5, type: "number", min: 0.05, unit: "min", doc: "between two polls" },
	devices: { default: [], type: "json", doc: "devices to watch, by IP or name: [\"192.168.178.20\", \"phone-anna\"]" },
	users: { default: {}, type: "json", doc: "who has which devices: {\"anna\": [\"phone-anna\"]}" },
	hold: { default: 15, type: "number", min: 0, unit: "min", doc: "a device stays present that long after it was seen" },
	holds: { default: {}, type: "json", doc: "own holds for some devices: {\"TELEFUNKEN-TV\": 2}" },
	probe_interval: { default: 60, type: "number", min: 0, unit: "s", doc: "between two probes of the devices, 0 none" },
	probe_ports: { default: [ 62078 ], type: "json", doc: "the TCP ports a probe tries" },
	wlan_on_activity: { default: true, type: "bool", doc: "a light, motion or button switches the WLAN on" },
	wlan_off_away: { default: 30, type: "number", min: 0, unit: "min", doc: "WLAN off after nobody is home that long, 0 never" },
	wlan_off_night: { default: 2000, type: "number", min: 0, unit: "kbit/s", doc: "WLAN off at night below this traffic, 0 never" },
	night: { default: "23:00-06:00", type: "string", doc: "the night, for wlan_off_night" },
	wlan_quiet: { default: 30, type: "number", min: 0, unit: "min", doc: "nothing moved that long before the WLAN goes off by itself" },
	wlan: { default: [ 1, 2 ], type: "json", doc: "the WLANConfiguration services fritzbox/wlan switches" },
	wake: { default: [], type: "json", doc: "watched devices to wake on LAN through the box: [\"MyCloudEX2Ultra\"], or with their MAC: {\"nas\": \"00:11:22:33:44:55\"}" },
};

/* keep in sync with enum action_code in include/plugin.h */
const ACT_INITIALIZED     = 2;
const ACT_PERIODIC_SECOND = 4;
const ACT_ALARM_AFTER     = 7;
const ACT_DEV_CHANGE      = 8;

/* TR-064 (tr64desc.xml, with a login) and the box's UPnP IGD
   (igddesc.xml, without one): GetAddonInfos with the 64 bit counters is
   only in the latter, which the box may have switched off */
const WAN = "urn:dslforum-org:service:WANCommonInterfaceConfig:1";
const IGD_WAN = "urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1";
const HOSTS = "urn:dslforum-org:service:Hosts:1";
const WLAN = "urn:dslforum-org:service:WLANConfiguration:";
const AVG_MIN = 15;
const MIN_MS = 60 * 1000;
/* the box's 32 bit counters, when it has no 64 bit ones */
const WRAP32 = 4294967296;

const TRAFFIC = [ "rx_bytes", "tx_bytes", "rx_rate", "tx_rate", "rx_avg15", "tx_avg15" ];
const DEV_FILES = [ "active", "seen", "via", "ip", "name", "mac", "wake" ];
const MAC_RE = /^([0-9A-F]{2}:){5}[0-9A-F]{2}$/i;
/* entry -> {at: ms, error} of the last wake asked for */
let woken = {};
const PRESENT_FILE = "fritzbox/devices/present";
/* entry -> the last probe of it got no answer */
let probe_failed = {};
const HOME_FILE = "fritzbox/home";
const USERS_HOME_FILE = "fritzbox/users/home";
const USER_FILES = [ "present", "since" ];
const STATUS_FILE = "status/fritzbox";
const CALL_FILE = "fritzbox/call";
const WLAN_FILE = "fritzbox/wlan";
const WEB_FILE = "web/fritzbox";

/* serviceType -> controlURL, from tr64desc.xml */
let services = null;
/* {t, rx, tx} of the polls in the last AVG_MIN minutes, oldest first,
   and the poll before this one, for the rate */
let samples = [];
let prev = null;
let traffic = {};
/* entry -> {active, ip, name, mac}, null when the box does not list it */
let devs = {};
/* entry -> {seen: ms, via, ip}, the last time it was there */
let pres = {};
/* entry -> present as told last (events) */
let told = {};
/* user -> {home, since: ms}, and anyone home; null until the first
   answers are in */
let users_told = {};
let home = null;
let next_probe = 0;
let probing = false;
/* a whole round of probes done, the presence is known */
let probed_once = false;
/* the hosts online at the last poll, null before the first list */
let online = null;
const LIST_FILE = "fritzbox/devices/list";
let polled = 0;
let next = 0;          /* the next poll, ms */
let busy = 0;          /* requests of this poll still out */
let error = "";
let call_answer = "";
/* service number -> {on, ssid}, as GetInfo answered at the last poll */
let wlan = {};
let wlan_busy = false;
/* the WLAN seen off since (the hold time stands still), on since */
let wlan_off_at = null;
let wlan_on_at = 0;
/* a light switched on, something moved, a button: last time */
let activity_at = 0;
let activity_what = "";
/* when home last changed */
let home_since = 0;

function opt(key, def)
{
	const v = ow.config(key);
	return v === null || v === undefined ? def : v;
}

function base()
{
	return String(opt("url", "http://fritz.box:49000")).replace(/\/+$/, "");
}

function interval_ms()
{
	const m = Number(opt("interval", 5));
	return (isFinite(m) && m >= 0.05 ? m : 5) * MIN_MS;
}

/* an option that is a list, also when it was saved as text: JSON, or
   names apart by commas or spaces */
function list_of(d)
{
	if (typeof d == "string") {
		try {
			d = JSON.parse(d);
		} catch (e) {
			d = d.split(/[\s,]+/);
		}
		if (typeof d == "string")
			d = [ d ];
	}
	// "list" and "present" are files of all of them
	return Array.isArray(d) ? d.map(e => String(e).trim())
		.filter(e => e && e != "list" && e != "present" && !/[\/\s]/.test(e)) : [];
}

/* user -> [entry, ...] as written */
function users_raw()
{
	let u = opt("users", {});
	if (typeof u == "string") {
		try {
			u = JSON.parse(u);
		} catch (e) {
			u = {};
		}
	}
	let out = {};
	if (!u || typeof u != "object" || Array.isArray(u))
		return out;
	for (const name of Object.keys(u))
		// "home" is the file of all of them
		if (name && name != "home" && !/[\/\s]/.test(name))
			out[name] = list_of(u[name]);
	return out;
}

/* The devices to watch, the option's and the users', and the users'
   with the same spelling: the box's names do not care for case, so
   "S10-von-Ingo" and "S10-von-INgo" are one device, written as it came
   first (devices, then users). */
function watched()
{
	let all = [];
	let by_key = {};
	const add = e => {
		const k = e.toLowerCase();
		if (!(k in by_key)) {
			by_key[k] = e;
			all.push(e);
		}
		return by_key[k];
	};
	for (const e of list_of(opt("devices", [])))
		add(e);
	const raw = users_raw();
	let u = {};
	for (const name of Object.keys(raw)) {
		u[name] = [];
		for (const e of raw[name]) {
			const c = add(e);
			if (!u[name].includes(c))
				u[name].push(c);
		}
	}
	return { entries: all, users: u };
}

/* user -> [entry, ...] */
function users()
{
	return watched().users;
}

function entries()
{
	return watched().entries;
}

/* entry -> MAC given in the option, "" for the box's: the watched
   devices that may be woken */
function wake_list()
{
	let w = opt("wake", []);
	if (typeof w == "string") {
		try {
			w = JSON.parse(w);
		} catch (e) {
			w = w.split(/[\s,]+/);
		}
	}
	let out = {};
	if (Array.isArray(w)) {
		for (const e of w)
			out[String(e).trim().toLowerCase()] = "";
	} else if (w && typeof w == "object") {
		for (const e of Object.keys(w))
			out[e.trim().toLowerCase()] = MAC_RE.test(String(w[e]).trim()) ? String(w[e]).trim() : "";
	}
	return out;
}

/* the MAC to wake an entry with, null: not to be woken, "": not known */
function wake_mac(e)
{
	const w = wake_list();
	const k = e.toLowerCase();
	if (!(k in w))
		return null;
	if (w[k])
		return w[k];
	const d = devs[e];
	return d && d.mac && MAC_RE.test(d.mac) ? d.mac : "";
}

function wake(e)
{
	const mac = wake_mac(e);
	if (mac === null)
		return false;
	if (!mac) {
		woken[e] = { at: Date.now(), error: "MAC not known" };
		ow.log("fritzbox: wake " + e + ": MAC not known");
		return false;
	}
	woken[e] = { at: Date.now(), error: null };
	soap(HOSTS, "X_AVM-DE_WakeOnLANByMACAddress", { NewMACAddress: mac }, function(err) {
		if (err) {
			woken[e].error = err;
			ow.log("fritzbox: wake " + e + ": " + err);
		} else
			ow.event("fritzbox device=" + e + " wake=1 mac=" + mac);
	});
	return true;
}

function wake_text(e)
{
	const w = woken[e];
	if (!w)
		return "";
	return (w.error ? "wake failed " + hhmm(w.at) + ": " + w.error : "wake sent " + hhmm(w.at));
}

/* the WLANConfiguration services to switch, as the box has them */
function wlan_services()
{
	let w = opt("wlan", [ 1, 2 ]);
	if (typeof w == "string")
		w = w.split(/[\s,\[\]]+/);
	if (!Array.isArray(w))
		w = [ 1, 2 ];
	return w.map(Number).filter(n => Number.isInteger(n) && n > 0
		&& services !== null && services[WLAN + n]);
}

/* GetInfo of each band, cb() when all answered */
function wlan_read(cb)
{
	const list = wlan_services();
	let left = list.length;

	if (!left)
		return cb("");
	let first = "";
	for (const n of list)
		soap(WLAN + n, "GetInfo", {}, function(err, out) {
			if (err)
				first = first || err;
			else
				wlan[n] = { on: out["NewEnable"] == "1", ssid: out["NewSSID"] || "" };
			if (--left == 0) {
				wlan_seen(Date.now());
				cb(first);
			}
		});
}

/* 1 with one band on at least, 0 all off, null not known */
function wlan_on()
{
	const list = wlan_services().filter(n => wlan[n]);
	if (!list.length)
		return null;
	return list.some(n => wlan[n].on) ? 1 : 0;
}

/* the bands not as wanted (on: true/false), by their numbers */
function wlan_not(on)
{
	return wlan_services().filter(n => wlan[n] && wlan[n].on != on);
}

/* "1:on 2:off" for the log */
function wlan_bands()
{
	return wlan_services().filter(n => wlan[n]).map(n => n + ":" + (wlan[n].on ? 1 : 0)).join(",");
}

/* the WLAN went off: the hold time stands still until it is on again,
   then the time off is not counted */
function wlan_seen(now)
{
	const on = wlan_on();

	if (on === 0 && wlan_off_at === null)
		wlan_off_at = now;
	else if (on === 1) {
		if (wlan_off_at !== null) {
			const gap = now - wlan_off_at;
			for (const e of Object.keys(pres))
				if (pres[e].seen <= wlan_off_at)
					pres[e].credit = (pres[e].credit || 0) + gap;
			wlan_off_at = null;
			wlan_on_at = now;
		} else if (!wlan_on_at)
			wlan_on_at = now;
	}
}

/* All bands on or off, one after the other: the box restarts its radio
   for each and may miss a second request sent meanwhile, and a request
   may not get out at all ("http busy" during a poll). A band that did
   not follow is asked again, twice at most. */
const WLAN_TRIES = 3;
function wlan_switch(on, reason, again, tries, err0)
{
	const list = again || wlan_services();
	const n_try = (tries || 0) + 1;
	let first = err0 || "";

	wlan_busy = true;
	const next = function(i) {
		if (i >= list.length)
			return done();
		soap(WLAN + list[i], "SetEnable", { NewEnable: on ? 1 : 0 }, function(err) {
			if (err)
				first = first || err;
			next(i + 1);
		});
	};
	const done = function() {
		// what the box did, rather than what was asked
		wlan_read(function(err2) {
			const wrong = wlan_not(on);
			if (wrong.length && n_try < WLAN_TRIES) {
				ow.log("fritzbox: wlan " + wrong.join(",") + " still " + (on ? "off" : "on") + ", again");
				return wlan_switch(on, reason, wrong, n_try, first || err2);
			}
			wlan_busy = false;
			if (first || err2) {
				error = first || err2;
				ow.log("fritzbox: wlan " + error);
			}
			if (wrong.length)
				ow.log("fritzbox: wlan " + wrong.join(",") + " did not switch " + (on ? "on" : "off"));
			ow.event("fritzbox wlan=" + wlan_on() + " bands=" + wlan_bands() + (reason ? " reason=" + reason : ""));
		});
	};
	next(0);
}

function xml_unescape(s)
{
	return s.replace(/&lt;/g, "<").replace(/&gt;/g, ">").replace(/&quot;/g, "\"")
		.replace(/&apos;/g, "'").replace(/&amp;/g, "&");
}

function xml_escape(s)
{
	return String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
}

/* the text of the first <tag> in xml, null without one */
function tag(xml, name)
{
	const m = new RegExp("<" + name + ">([^<]*)</" + name + ">").exec(xml);
	return m ? xml_unescape(m[1]) : null;
}

function parse_desc(xml)
{
	let map = {};
	const re = /<service>([\s\S]*?)<\/service>/g;
	let m;

	while ((m = re.exec(xml)) !== null) {
		const type = tag(m[1], "serviceType"), url = tag(m[1], "controlURL");
		if (type && url)
			map[type] = url;
	}
	return map;
}

/* the service list once, then cb(err) */
function with_services(cb)
{
	if (services !== null)
		return cb("");
	if (!ow.http_get(base() + "/tr64desc.xml", function(status, body) {
		if (status != 200)
			return cb("tr64desc.xml: " + status + " " + body.slice(0, 80));
		const map = parse_desc(body);
		if (!Object.keys(map).length)
			return cb("tr64desc.xml: no services");
		// the IGD as well, if the box has it on
		if (!ow.http_get(base() + "/igddesc.xml", function(status, body) {
			if (status == 200)
				Object.assign(map, parse_desc(body));
			services = map;
			cb("");
		})) {
			services = map;
			cb("");
		}
	}))
		cb("http not available");
}

/* A TR-064 action, cb(err, {NewX: "value", ...}) */
function soap(service, action, params, cb)
{
	with_services(function(err) {
		if (err)
			return cb(err, null);
		const ctl = services[service];
		if (!ctl)
			return cb("no service " + service, null);
		let args = "";
		for (const k of Object.keys(params || {}))
			args += "<" + k + ">" + xml_escape(params[k]) + "</" + k + ">";
		const body = '<?xml version="1.0" encoding="utf-8"?>'
			+ '<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"'
			+ ' s:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body>'
			+ '<u:' + action + ' xmlns:u="' + service + '">' + args + '</u:' + action + '>'
			+ '</s:Body></s:Envelope>';
		const opts = {
			headers: [ 'Content-Type: text/xml; charset="utf-8"',
				'SOAPACTION: "' + service + '#' + action + '"' ],
			user: String(opt("user", "")),
			password: String(opt("password", "")),
		};
		if (!ow.http_post(base() + ctl, body, opts, function(status, text) {
			if (status != 200) {
				const code = tag(text, "errorCode"), desc = tag(text, "errorDescription");
				return cb(action + ": " + status
					+ (code ? " " + code + " " + (desc || "") : status ? "" : " " + text), null);
			}
			let out = {};
			const re = /<(New[\w-]+)>([^<]*)<\/\1>/g;
			let m;
			while ((m = re.exec(text)) !== null)
				out[m[1]] = xml_unescape(m[2]);
			cb("", out);
		}))
			cb("http busy", null);
	});
}

function kbits(bytes, ms)
{
	return ms > 0 ? Math.round(bytes * 8 / ms * 10) / 10 : null;
}

/* bytes between two counter readings; a 32 bit one may have wrapped */
function delta(a, b, wide)
{
	const d = b - a;
	return d >= 0 ? d : wide ? null : d + WRAP32;
}

function got_traffic(out, now)
{
	const wide = out["NewX_AVM_DE_TotalBytesReceived64"] !== undefined;
	const rx = Number(wide ? out["NewX_AVM_DE_TotalBytesReceived64"] : out["NewTotalBytesReceived"]);
	const tx = Number(wide ? out["NewX_AVM_DE_TotalBytesSent64"] : out["NewTotalBytesSent"]);

	if (!isFinite(rx) || !isFinite(tx)) {
		error = "no byte counters";
		return;
	}
	const s = { t: now, rx: rx, tx: tx };
	// a reconnect starts the counters again
	if (prev && (delta(prev.rx, rx, wide) === null || delta(prev.tx, tx, wide) === null)) {
		samples = [];
		prev = null;
	}
	traffic = { rx_bytes: rx, tx_bytes: tx, rx_rate: null, tx_rate: null, rx_avg15: null, tx_avg15: null };
	if (prev) {
		traffic.rx_rate = kbits(delta(prev.rx, rx, wide), now - prev.t);
		traffic.tx_rate = kbits(delta(prev.tx, tx, wide), now - prev.t);
	}
	prev = s;
	samples.push(s);
	// the oldest one kept is about AVG_MIN old, half a poll of slack
	const keep = now - AVG_MIN * MIN_MS - interval_ms() / 2;
	samples = samples.filter(x => x.t >= keep);
	if (samples.length >= 2) {
		// step by step, for counters that wrapped
		let drx = 0, dtx = 0;
		for (let i = 1; i < samples.length; i++) {
			drx += delta(samples[i - 1].rx, samples[i].rx, wide);
			dtx += delta(samples[i - 1].tx, samples[i].tx, wide);
		}
		traffic.rx_avg15 = kbits(drx, now - samples[0].t);
		traffic.tx_avg15 = kbits(dtx, now - samples[0].t);
	}
}

function parse_hosts(xml)
{
	let hosts = [];
	const re = /<Item>([\s\S]*?)<\/Item>/g;
	let m;

	while ((m = re.exec(xml)) !== null)
		hosts.push({
			ip: tag(m[1], "IPAddress") || "",
			name: tag(m[1], "HostName") || "",
			mac: tag(m[1], "MACAddress") || "",
			active: tag(m[1], "Active") == "1",
		});
	return hosts;
}

function ip_key(ip)
{
	const p = ip.split(".");
	return p.length == 4 ? p.reduce((a, x) => a * 256 + (+x || 0), 0) : Infinity;
}

function got_hosts(hosts)
{
	online = hosts.filter(h => h.active)
		.sort((a, b) => ip_key(a.ip) - ip_key(b.ip) || (a.ip < b.ip ? -1 : a.ip > b.ip ? 1 : 0));
	for (const e of entries()) {
		const k = e.toLowerCase();
		// an active one first: a name can be listed more than once
		const found = hosts.filter(h => h.ip == e || h.name.toLowerCase() == k)
			.sort((a, b) => b.active - a.active);
		const h = found.length ? found[0] : null;
		devs[e] = h;
		// one with a hold of its own is gone when its probe fails,
		// whatever the box still lists
		if (h && h.active && !(probe_failed[e] && own_hold_ms(e) !== null))
			pres[e] = { seen: Date.now(), via: "box", ip: h.ip };
	}
}

function done(err)
{
	if (err && !error)
		error = err;
	if (--busy > 0)
		return;
	polled = Date.now();
	if (error) {
		ow.log("fritzbox: " + error);
		// the box may have been updated: read its services again
		services = null;
	}
}

/* the counters: GetAddonInfos of the IGD, else the two TR-064 ones of
   32 bits */
function traffic_poll(now)
{
	busy++;
	if (services[IGD_WAN])
		return soap(IGD_WAN, "GetAddonInfos", {}, function(err, out) {
			if (!err)
				got_traffic(out, now);
			done(err);
		});
	soap(WAN, "GetTotalBytesReceived", {}, function(err, rx) {
		if (err)
			return done(err);
		soap(WAN, "GetTotalBytesSent", {}, function(err, tx) {
			if (!err)
				got_traffic(Object.assign({}, rx, tx), now);
			done(err);
		});
	});
}

/* the services first, then the traffic and the devices side by side */
function poll(now)
{
	device_files();
	error = "";
	busy = 1;
	with_services(function(err) {
		if (err)
			return done(err);
		traffic_poll(now);
		hosts();
		if (wlan_services().length && !wlan_busy) {
			busy++;
			wlan_read(done);
		}
		done("");
	});
}

function hosts()
{
	busy++;
	soap(HOSTS, "X_AVM-DE_GetHostListPath", {}, function(err, out) {
		const path = out ? out["NewX_AVM-DE_HostListPath"] : null;
		if (err || !path)
			return done(err || "no host list");
		if (!ow.http_get(base() + (path[0] == "/" ? "" : "/") + path, function(status, body) {
			if (status != 200)
				return done("host list: " + status);
			got_hosts(parse_hosts(body));
			done("");
		}))
			done("http busy");
	});
}

function is_ip(s)
{
	return /^\d{1,3}(\.\d{1,3}){3}$/.test(s);
}

function hold_ms()
{
	const m = Number(opt("hold", 15));
	return (isFinite(m) && m >= 0 ? m : 15) * MIN_MS;
}

/* the device's own hold from holds, in ms, null for none */
function own_hold_ms(e)
{
	const h = opt("holds", null);
	if (!h || typeof h != "object" || Array.isArray(h))
		return null;
	const k = e.toLowerCase();
	for (const name of Object.keys(h))
		if (name.toLowerCase() == k) {
			const m = Number(h[name]);
			return isFinite(m) && m >= 0 ? m * MIN_MS : null;
		}
	return null;
}

/* a device's hold: its own, else the one of all */
function hold_of(e)
{
	const own = own_hold_ms(e);
	return own !== null ? own : hold_ms();
}

function present(e, now)
{
	const p = pres[e];
	if (!p)
		return false;
	// the time with the WLAN off does not count
	const ref = wlan_off_at !== null && p.seen <= wlan_off_at ? wlan_off_at : now;
	return ref - (p.seen + (p.credit || 0)) <= hold_of(e);
}

/* the address to probe: the entry's own, or the box's for a name */
function probe_ip(e)
{
	if (is_ip(e))
		return e;
	const d = devs[e];
	return d && d.ip && is_ip(d.ip) ? d.ip : null;
}

/* one device after the other, not to fill the queue */
function probe_all()
{
	const list = entries().filter(e => probe_ip(e) !== null);
	let ports = opt("probe_ports", null);
	if (!Array.isArray(ports))
		ports = null;
	let i = 0;

	probing = true;
	(function step() {
		if (i >= list.length) {
			probing = false;
			probed_once = true;
			return;
		}
		const e = list[i++], ip = probe_ip(e);
		let queued;
		try {
			queued = ow.probe(ip, ports, function(alive, how) {
				if (alive)
					pres[e] = { seen: Date.now(), via: how, ip: ip };
				probe_failed[e] = !alive;
				step();
			});
		} catch (err) {
			ow.log("fritzbox: probe " + ip + ": " + err);
			queued = false;
		}
		if (!queued) {
			probing = false;
			probed_once = true;
		}
	})();
}

/* events for the devices that came or went */
function presence_check(now)
{
	for (const e of entries()) {
		const p = present(e, now);
		if (told[e] !== undefined && told[e] != p)
			ow.event("fritzbox device=" + e + " active=" + (p ? 1 : 0)
				+ (p ? " via=" + pres[e].via : ""));
		told[e] = p;
	}
	const u = users();
	let any = false;
	for (const name of Object.keys(u)) {
		const h = u[name].some(e => present(e, now));
		const t = users_told[name];
		if (t === undefined || t.home != h) {
			if (t !== undefined)
				ow.event("fritzbox user=" + name + " home=" + (h ? 1 : 0));
			users_told[name] = { home: h, since: now };
		}
		any = any || h;
	}
	// a light, a motion: someone is in
	const by_activity = activity_at > 0 && now - activity_at <= hold_ms();
	any = any || by_activity;
	if (home !== null && home != any)
		ow.event("fritzbox home=" + (any ? 1 : 0)
			+ (any && by_activity && !Object.keys(u).some(n => users_told[n].home)
				? " via=" + activity_what : ""));
	if (home !== any)
		home_since = now;
	home = any;
}

function minutes_opt(key, def)
{
	const m = Number(opt(key, def));
	return isFinite(m) && m >= 0 ? m : def;
}

/* "23:00-06:00", over midnight or not */
function in_night(now)
{
	const m = /^(\d{1,2}):(\d{2})\s*-\s*(\d{1,2}):(\d{2})$/.exec(String(opt("night", "23:00-06:00")).trim());
	if (!m)
		return false;
	const from = +m[1] * 60 + +m[2], to = +m[3] * 60 + +m[4];
	const d = new Date(now);
	const t = d.getHours() * 60 + d.getMinutes();
	return from <= to ? t >= from && t < to : t >= from || t < to;
}

/* a light, a motion detector, a button */
/* the lights as they were a second ago, "rom/pin" -> on */
let lights = null;
/* the last look at the WLAN for an activity, ms */
let activity_check = 0;
const ACTIVITY_CHECK_MS = 30 * 1000;

function activity(what, now)
{
	activity_at = now;
	activity_what = what;
	if (opt("wlan_on_activity", true) === false || wlan_busy || services === null
	    || !wlan_services().length)
		return;
	// known off, or a band of it: on at once, all of them
	if (wlan_on() === 0 || wlan_not(true).length) {
		ow.log("fritzbox: wlan on, " + what);
		return wlan_switch(true, what);
	}
	// known on, but that may be minutes old (the box's own WLAN timer,
	// a switch on the box): ask the box, not more than every 30 s
	if (now - activity_check < ACTIVITY_CHECK_MS)
		return;
	activity_check = now;
	wlan_busy = true;
	wlan_read(function(err) {
		wlan_busy = false;
		if (!err && (wlan_on() === 0 || wlan_not(true).length)) {
			ow.log("fritzbox: wlan on, " + what + " (" + (wlan_on() === 0 ? "it was off" : "a band was off") + ")");
			wlan_switch(true, what);
		}
	});
}

/* A light switched, however: by the page, a script, a switch of the
   owSlave itself, a PWM one. The events do not tell every one of
   them, the pins' state does */
function lights_check(now)
{
	let cur = {};
	let changed = false;

	for (const p of ow.pins("light") || []) {
		const k = p.rom + "/" + p.pin;
		cur[k] = !!p.on;
		if (lights !== null && k in lights && lights[k] != cur[k])
			changed = true;
	}
	lights = cur;
	if (changed)
		activity("light", now);
}

/* off by itself: nobody at home for a while, or a quiet night */
function wlan_auto(now)
{
	if (wlan_busy || wlan_on() !== 1 || home === null)
		return;
	const quiet = minutes_opt("wlan_quiet", 30) * MIN_MS;
	if (now - wlan_on_at < quiet)
		return;
	const away = minutes_opt("wlan_off_away", 30);
	if (away > 0 && Object.keys(users()).length && home === false
	    && now - home_since >= away * MIN_MS) {
		ow.log("fritzbox: wlan off, nobody at home");
		return wlan_switch(false, "away");
	}
	const limit = Number(opt("wlan_off_night", 2000));
	if (limit > 0 && in_night(now) && typeof traffic.rx_avg15 == "number"
	    && traffic.rx_avg15 < limit && now - activity_at >= quiet) {
		ow.log("fritzbox: wlan off, a quiet night");
		wlan_switch(false, "night");
	}
}

function add_files()
{
	for (const k of TRAFFIC)
		ow.file_add("fritzbox/" + k, 24);
	ow.file_add(CALL_FILE, 4096);
	ow.file_add(STATUS_FILE, 1024);
	ow.file_add(LIST_FILE, 16384);
	ow.file_add(PRESENT_FILE, 4096);
	ow.file_add(HOME_FILE, 8);
	ow.file_add(WEB_FILE, 16384);
	ow.file_add(USERS_HOME_FILE, 4096);
	ow.file_add(WLAN_FILE, 8);
	device_files();
}

/* the files of the devices as the option lists them now: it may have
   been written since */
let filed = [];
function device_files()
{
	const now = entries();

	for (const e of filed)
		if (!now.includes(e)) {
			for (const f of DEV_FILES)
				ow.file_remove("fritzbox/devices/" + e + "/" + f);
			delete devs[e];
			delete pres[e];
			delete told[e];
			delete woken[e];
		}
	for (const e of now)
		if (!filed.includes(e))
			for (const f of DEV_FILES)
				ow.file_add("fritzbox/devices/" + e + "/" + f, 64);
	filed = now;

	const u = Object.keys(users());
	for (const name of user_filed)
		if (!u.includes(name)) {
			for (const f of USER_FILES)
				ow.file_remove("fritzbox/users/" + name + "/" + f);
			delete users_told[name];
		}
	for (const name of u)
		if (!user_filed.includes(name))
			for (const f of USER_FILES)
				ow.file_add("fritzbox/users/" + name + "/" + f, 16);
	user_filed = u;
}
let user_filed = [];

function hhmm(ms)
{
	const d = new Date(ms);
	return ("0" + d.getHours()).slice(-2) + ":" + ("0" + d.getMinutes()).slice(-2);
}

function value(v)
{
	return v === null || v === undefined ? "" : v + "\n";
}

function mbits(kbit)
{
	return typeof kbit == "number" ? (kbit / 1000).toFixed(1) : "-";
}

/* the cards of the web page, see web.cpp */
function web_panels()
{
	const now = Date.now();
	let cards = [];

	let net = [];
	const w = wlan_on();
	if (w !== null) {
		// on only with all bands on: switching it then gets the others on
		const off = wlan_not(true);
		let row = { label: "WLAN", on: w == 1 && !off.length, switch: WLAN_FILE };
		if (w == 1 && off.length)
			row.value = off.map(n => (wlan[n].ssid || "band " + n)).join(", ") + " off";
		net.push(row);
	}
	if (home !== null)
		net.push({ label: "Home", on: home,
			value: (home ? "someone" : "nobody") + " since " + hhmm(home_since) });
	if (traffic.rx_bytes !== undefined)
		net.push({ label: "Internet",
			value: "\u2193 " + mbits(traffic.rx_avg15) + "  \u2191 " + mbits(traffic.tx_avg15) + " Mbit/s" });
	if (activity_at)
		net.push({ label: "Last activity", value: activity_what + " " + hhmm(activity_at) });
	if (online !== null)
		net.push({ label: "Online", value: online.length + " devices" });
	if (error)
		net.push({ label: "Error", value: error });
	cards.push({ title: "Network", order: 20, rows: net });

	const u = users();
	if (Object.keys(u).length) {
		let rows = [];
		for (const name of Object.keys(u)) {
			const t = users_told[name];
			rows.push({ label: name, on: t ? t.home : false,
				value: t ? (t.home ? "home" : "away") + " since " + hhmm(t.since) : "-" });
		}
		cards.push({ title: "People", order: 21, rows: rows });
	}

	const list = entries();
	if (list.length) {
		// whose it is: only those of a user count for home
		let owner = {};
		for (const name of Object.keys(u))
			for (const e of u[name])
				owner[e] = owner[e] ? owner[e] + ", " + name : name;
		let rows = [];
		for (const e of list) {
			const p = pres[e], ip = probe_ip(e);
			let row = { label: e, on: present(e, now),
				value: (owner[e] || "no user") + " \u00b7 "
					+ (p ? p.via + " " + hhmm(p.seen) : "not seen") + (ip && ip != e ? " \u00b7 " + ip : "") };
			// switching it on wakes it
			if (wake_mac(e) !== null) {
				row.switch = "fritzbox/devices/" + e + "/wake";
				const t = wake_text(e);
				if (t)
					row.value += " \u00b7 " + t;
			}
			rows.push(row);
		}
		cards.push({ title: "Devices", order: 22, rows: rows });
	}
	return JSON.stringify(cards) + "\n";
}

function onRead(path)
{
	if (path == WEB_FILE)
		return web_panels();
	if (path == STATUS_FILE) {
		let t = "";
		for (const k of TRAFFIC)
			if (traffic[k] !== undefined)
				t += k + " " + (traffic[k] === null ? "-" : traffic[k]) + "\n";
		const now = Date.now();
		for (const e of entries()) {
			const p = pres[e], ip = probe_ip(e);
			t += "device " + e + " " + (present(e, now) ? "present" : "away")
				+ (p ? " " + p.via + " " + hhmm(p.seen) : "")
				+ (ip ? " " + ip : "") + "\n";
		}
		for (const n of wlan_services())
			if (wlan[n])
				t += "wlan " + n + " " + (wlan[n].on ? "on " : "off ") + wlan[n].ssid + "\n";
		for (const name of Object.keys(users())) {
			const ut = users_told[name];
			if (ut)
				t += "user " + name + " " + (ut.home ? "home" : "away") + " since " + hhmm(ut.since) + "\n";
		}
		if (home !== null)
			t += "home " + (home ? 1 : 0) + " since " + hhmm(home_since) + "\n";
		if (activity_at)
			t += "activity " + activity_what + " " + hhmm(activity_at) + "\n";
		t += polled ? "polled " + hhmm(polled) + ", next " + hhmm(next) + "\n" : "waiting\n";
		if (error)
			t += "error " + error + "\n";
		return t;
	}
	if (path == CALL_FILE)
		return call_answer;
	if (path == WLAN_FILE)
		return value(wlan_on());
	if (path == LIST_FILE) {
		let t = online === null ? "" : online.map(h => (h.ip || "-") + " "
			+ (h.mac || "-") + " " + h.name + "\n").join("");
		// what only a probe found
		const now = Date.now();
		for (const e of entries()) {
			const p = pres[e];
			if (p && p.via != "box" && now - p.seen <= interval_ms() + 60000
			    && !(online || []).some(h => h.ip == p.ip))
				t += p.ip + " - " + e + "\n";
		}
		return t;
	}
	if (path == HOME_FILE)
		return home === null ? "" : (home ? "1\n" : "0\n");
	if (path == USERS_HOME_FILE)
		return Object.keys(users()).filter(n => users_told[n] && users_told[n].home)
			.map(n => n + "\n").join("");
	if (path.startsWith("fritzbox/users/")) {
		const rest = path.slice("fritzbox/users/".length);
		const i = rest.lastIndexOf("/");
		const ut = users_told[rest.slice(0, i)], f = rest.slice(i + 1);
		if (!ut)
			return "";
		return f == "present" ? (ut.home ? "1\n" : "0\n") : hhmm(ut.since) + "\n";
	}
	if (path == PRESENT_FILE) {
		const now = Date.now();
		return entries().filter(e => present(e, now))
			.map(e => e + " " + pres[e].via + " " + hhmm(pres[e].seen) + "\n").join("");
	}
	if (path.startsWith("fritzbox/devices/")) {
		const rest = path.slice("fritzbox/devices/".length);
		const i = rest.lastIndexOf("/");
		const e = rest.slice(0, i), f = rest.slice(i + 1);
		const d = devs[e], p = pres[e];
		if (f == "active")
			return present(e, Date.now()) ? "1\n" : "0\n";
		if (f == "seen")
			return p ? hhmm(p.seen) + "\n" : "";
		if (f == "via")
			return p ? p.via + "\n" : "";
		if (f == "wake")
			return wake_mac(e) === null ? "" : value(wake_text(e) || (present(e, Date.now()) ? "awake" : "asleep"));
		if (f == "ip" && !d)
			return value(probe_ip(e));
		return d ? value(d[f]) : "";
	}
	return value(traffic[path.slice("fritzbox/".length)]);
}

function onWrite(path, data)
{
	if (path.startsWith("fritzbox/devices/") && path.endsWith("/wake")) {
		const e = path.slice("fritzbox/devices/".length, -"/wake".length);
		const v = String(data).trim().toLowerCase();
		if (v == "0" || v == "false" || v == "off")
			return wake_mac(e) !== null;
		if (v != "1" && v != "true" && v != "on")
			return false;
		// before the first poll the box's services are not known yet
		if (services === null)
			return false;
		return wake(e);
	}
	if (path == WLAN_FILE) {
		const v = String(data).trim().toLowerCase();
		const on = v == "1" || v == "on" || v == "true";
		if (!on && v != "0" && v != "off" && v != "false")
			return false;
		// before the first poll the box's services are not known yet
		if (services === null || !wlan_services().length || wlan_busy)
			return false;
		wlan_switch(on, "file");
		return true;
	}
	if (path != CALL_FILE)
		return false;
	let c;
	try {
		c = JSON.parse(data);
	} catch (e) {
		return false;
	}
	if (!c || typeof c.service != "string" || typeof c.action != "string"
	    || !/^[\w-]+$/.test(c.action))
		return false;
	const params = c.params && typeof c.params == "object" ? c.params : {};
	for (const k of Object.keys(params))
		if (!/^[\w-]+$/.test(k))
			return false;
	call_answer = "{\"status\":\"pending\"}\n";
	soap(c.service, c.action, params, function(err, out) {
		let a = err ? { status: 0, error: err } : Object.assign({ status: 200 }, out);
		call_answer = JSON.stringify(a) + "\n";
	});
	return true;
}

function onAction(code, val, data)
{
	switch (code) {
	case ACT_INITIALIZED:
		add_files();
		return 1;

	case ACT_DEV_CHANGE:
		// a light switched on
		if (data && Array.isArray(data.changed))
			for (const c of data.changed)
				if (c.role == "light") {
					activity("light", Date.now());
					break;
				}
		return 0;

	case ACT_ALARM_AFTER:
		// an input of a motion detector or a button, or a light the
		// owSlave switched itself
		if (data && data.rom && data.latch) {
			for (const role of [ "motion", "button", "light" ]) {
				const hit = (ow.pins(role) || []).some(p =>
					p.rom == data.rom && (data.latch & (1 << p.pin)));
				if (hit) {
					activity(role, Date.now());
					break;
				}
			}
		}
		return 0;

	case ACT_PERIODIC_SECOND: {
		const now = Date.now();
		lights_check(now);
		const pi = Number(opt("probe_interval", 60));
		// after the box's list: the addresses of the names come from it
		if (pi > 0 && !probing && now >= next_probe && polled) {
			next_probe = now + pi * 1000;
			probe_all();
		}
		// once the first answers are in, not to tell of every device at
		// a start
		if (polled && (!(pi > 0) || probed_once)) {
			presence_check(now);
			wlan_auto(now);
		}
		if (busy > 0 || now < next)
			return 0;
		next = now + interval_ms();
		poll(now);
		return 0;
	}
	}
	return 0;
}
