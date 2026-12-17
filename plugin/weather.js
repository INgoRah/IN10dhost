/*
 * Weather: today's minimum and maximum, the current temperature, rain
 * and sunshine from Open-Meteo (free, no key), for a place. Fetched at
 * fixed times of the day (times), always at 04:30 for the day's
 * minimum and maximum early on, and once when the script starts. A
 * failed fetch is tried again every 10 minutes until the next time.
 *
 *   "jsengine": { "scripts": [
 *       { "path": "/opt/lib/in10dfs/weather.js",
 *         "options": { "latitude": 48.035, "longitude": 11.598 } }
 *   ] }
 *
 * Options, all optional:
 *   latitude, longitude  the place, degrees north and east
 *   times                when to fetch, local time: ["07:00", "12:00", ...];
 *                        04:30 is always one of them. Default
 *                        04:30 07:00 10:00 13:00 16:00 19:00
 *   iobroker             e.g. "http://localhost:8087": each new reading
 *                        is also set there through its simple-api
 *   iobroker_prefix      the states set, "0_userdata.0.weather": <prefix>.tmin,
 *                        .tmax, .temp, .rain, .rain_prob, .sun. Create them
 *                        in ioBroker first, simple-api does not.
 *   url                  the forecast API, "https://api.open-meteo.com/v1/forecast"
 *                        (another server with the same API)
 *
 * Files (empty until the first answer):
 *   weather/tmin       today's minimum, °C
 *   weather/tmax       today's maximum, °C
 *   weather/temp       the temperature now, °C
 *   weather/rain       today's rain, mm
 *   weather/rain_prob  the chance of rain today, %
 *   weather/sun        today's sunshine as a share of the daylight, %
 *   weather/clouds     the cloud cover now, %
 *   weather/hourly     the next 48 hours as JSON, for heating.js:
 *                      {"fetched": <unix s>, "hours": [[<unix s>, °C,
 *                      W/m² sun], ...]}, the first one the hour now is in
 *   status/weather     all of it, and when it was fetched
 *
 * The web plugin shows it on its page, from status/weather.
 *
 * Needs jsengine built with libcurl (ow.http_get()).
 */

/* the options, with their defaults, for the settings page */
var OPTIONS = {
	latitude: { default: 48.035, type: "number", min: -90, max: 90, doc: "the place, degrees north" },
	longitude: { default: 11.598, type: "number", min: -180, max: 180, doc: "the place, degrees east" },
	times: { default: [ "04:30", "07:00", "10:00", "13:00", "16:00", "19:00" ], type: "json",
		doc: "when to fetch, local time; 04:30 always" },
	iobroker: { default: "", type: "string", doc: "e.g. http://localhost:8087: each reading also set there" },
	iobroker_prefix: { default: "0_userdata.0.weather", type: "string", doc: "the ioBroker states set" },
	url: { default: "https://api.open-meteo.com/v1/forecast", type: "string", web: false, doc: "the forecast API" },
};

/* keep in sync with enum action_code in include/plugin.h */
const ACT_INITIALIZED     = 2;
const ACT_PERIODIC_SECOND = 4;

const LATITUDE  = 48.035;
const LONGITUDE = 11.598;
/* always fetched, whatever times says */
const FIRST = "04:30";
const TIMES = [ FIRST, "07:00", "10:00", "13:00", "16:00", "19:00" ];
/* after a failed fetch, the next try */
const RETRY_MIN = 10;

const FILES = [ "tmin", "tmax", "temp", "rain", "rain_prob", "sun", "clouds" ];
const STATUS_FILE = "status/weather";
const MIN_MS = 60 * 1000;

/* the last good answer */
let w = null;
let fetched = 0;      /* when w came, ms */
/* the time fetched for last, see slot() */
let done = "";
let tried = 0;        /* the last request, ms */
let busy = false;
/* bad entries of times, logged once */
let warned = {};
let error = "";

function opt(key, def)
{
	const v = ow.config(key);
	return v === null || v === undefined ? def : v;
}

function day_of(ms)
{
	const d = new Date(ms);
	return d.getFullYear() * 10000 + (d.getMonth() + 1) * 100 + d.getDate();
}

function url()
{
	return opt("url", "https://api.open-meteo.com/v1/forecast")
		+ "?latitude=" + opt("latitude", LATITUDE)
		+ "&longitude=" + opt("longitude", LONGITUDE)
		+ "&current=temperature_2m,cloud_cover"
		+ "&daily=temperature_2m_min,temperature_2m_max,precipitation_sum,"
		+ "precipitation_probability_max,sunshine_duration,daylight_duration"
		+ "&hourly=temperature_2m,shortwave_radiation"
		+ "&timezone=auto&timeformat=unixtime&forecast_days=3";
}

function round1(v)
{
	return typeof v === "number" ? Math.round(v * 10) / 10 : null;
}

/* the hours from the one now is in, HOURS of them */
const HOURS = 48;
function hours(j, now)
{
	const h = j.hourly;
	let out = [];
	if (!h || !Array.isArray(h.time))
		return out;
	const from = Math.floor(now / 1000) - 3600;
	for (let i = 0; i < h.time.length && out.length < HOURS; i++) {
		const t = h.time[i];
		const temp = (h.temperature_2m || [])[i];
		if (t <= from || typeof temp !== "number")
			continue;
		const rad = (h.shortwave_radiation || [])[i];
		out.push([ t, round1(temp), typeof rad === "number" ? Math.round(rad) : null ]);
	}
	return out;
}

function parse(body)
{
	const j = JSON.parse(body);
	const d = j.daily, c = j.current;
	const sun = d.daylight_duration[0] > 0
		? Math.round(100 * d.sunshine_duration[0] / d.daylight_duration[0]) : 0;

	return {
		tmin: round1(d.temperature_2m_min[0]),
		tmax: round1(d.temperature_2m_max[0]),
		temp: round1(c.temperature_2m),
		rain: round1(d.precipitation_sum[0]),
		rain_prob: d.precipitation_probability_max[0],
		sun: Math.min(100, sun),
		clouds: c.cloud_cover,
		hours: hours(j, Date.now()),
	};
}

/* the new reading to ioBroker, when asked to */
function push(v)
{
	const iob = opt("iobroker", "");
	const prefix = opt("iobroker_prefix", "0_userdata.0.weather");

	if (!iob)
		return;
	let q = [];
	for (const k of FILES)
		if (k != "clouds" && v[k] !== null)
			q.push(encodeURIComponent(prefix + "." + k) + "=" + v[k]);
	ow.http_get(iob + "/setBulk?" + q.join("&") + "&ack=true", function(status, body) {
		if (status != 200)
			ow.log("weather: ioBroker " + status + " " + body.slice(0, 80));
	});
}

function fetch(now)
{
	const want = slot(now);

	tried = now;
	busy = ow.http_get(url(), function(status, body) {
		busy = false;
		if (status != 200) {
			error = status + " " + body.slice(0, 80);
			ow.log("weather: " + error);
			return;
		}
		try {
			w = parse(body);
		} catch (e) {
			error = "bad answer: " + e;
			ow.log("weather: " + error);
			return;
		}
		fetched = Date.now();
		done = want;
		error = "";
		ow.event("weather tmin=" + w.tmin + " tmax=" + w.tmax + " temp=" + w.temp
			+ " rain=" + w.rain + " rain_prob=" + w.rain_prob + " sun=" + w.sun);
		push(w);
	});
	if (!busy)
		error = "http_get not available";
}

function hhmm(ms)
{
	const d = new Date(ms);
	return ("0" + d.getHours()).slice(-2) + ":" + ("0" + d.getMinutes()).slice(-2);
}

/* the fetch times in minutes of the day, sorted, FIRST among them */
function minutes()
{
	let list = opt("times", TIMES);
	let out = [];

	if (!Array.isArray(list))
		list = TIMES;
	for (const t of list.concat([ FIRST ])) {
		const m = /^(\d{1,2}):(\d{2})$/.exec(String(t).trim());
		if (m && m[1] < 24 && m[2] < 60)
			out.push(m[1] * 60 + +m[2]);
		else if (!warned[t]) {
			warned[t] = true;
			ow.log("weather: ignoring time " + t);
		}
	}
	return Array.from(new Set(out)).sort((a, b) => a - b);
}

/* The last fetch time that has come, as "<day> <minute>": before the
   first one of a day it is the day before's last one */
function slot(now)
{
	const d = new Date(now);
	const m = d.getHours() * 60 + d.getMinutes();
	const list = minutes();
	const past = list.filter(t => t <= m);

	if (past.length)
		return day_of(now) + " " + past[past.length - 1];
	return day_of(now - 24 * 60 * MIN_MS) + " " + list[list.length - 1];
}

/* a new time has come (or none was fetched for yet, at the start) */
function due(now)
{
	if (busy)
		return false;
	if (error && now - tried < RETRY_MIN * MIN_MS)
		return false;
	return slot(now) != done;
}

/* the next time to come, "HH:MM" */
function next_time(now)
{
	const d = new Date(now);
	const m = d.getHours() * 60 + d.getMinutes();
	const list = minutes();
	const t = list.find(t => t > m);
	const n = t === undefined ? list[0] : t;

	return ("0" + Math.floor(n / 60)).slice(-2) + ":" + ("0" + n % 60).slice(-2);
}

function onRead(path)
{
	if (path == STATUS_FILE) {
		if (w === null)
			return error ? "error " + error + "\n" : "waiting\n";
		let t = "";
		for (const k of FILES)
			t += k + " " + (w[k] === null ? "-" : w[k]) + "\n";
		t += "fetched " + hhmm(fetched) + ", next " + next_time(Date.now()) + "\n";
		if (error)
			t += "error " + error + "\n";
		return t;
	}
	if (path == "weather/hourly")
		return w === null ? "" : JSON.stringify({ fetched: Math.floor(fetched / 1000), hours: w.hours });
	const k = path.slice("weather/".length);
	if (w === null || w[k] === null || w[k] === undefined)
		return "";
	return w[k] + "\n";
}

function onAction(code, val, data)
{
	switch (code) {
	case ACT_INITIALIZED:
		for (const k of FILES)
			ow.file_add("weather/" + k, 16);
		ow.file_add(STATUS_FILE, 256);
		ow.file_add("weather/hourly", 4096);
		return 1;

	case ACT_PERIODIC_SECOND: {
		const now = Date.now();
		if (due(now))
			fetch(now);
		return 0;
	}
	}
	return 0;
}
