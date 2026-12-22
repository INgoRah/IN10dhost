/*
 * heating - the heating per room: a temperature sensor, one or more
 * heating relays and a day profile of temperatures, for workdays and
 * for weekends (public holidays and days off count as weekend days).
 * Runs in the board alone, no internet needed.
 *
 *   { "path": "/opt/lib/in10dfs/heating.js", "options": {
 *       "mode": "shadow",
 *       "holiday_state": "BW",
 *       "rooms": {
 *         "wohnzimmer": {
 *           "sensor": "28.0701F8FE6677C9",
 *           "relays": [ { "rom": "29.0101FEFE66774F", "pin": 2 },
 *                       { "rom": "29.0C01F3FE667798", "pin": 2, "factor": 0.8 } ],
 *           "workday": { "05:00": 21, "08:00": 20, "16:00": 21.5, "22:30": 18 },
 *           "weekend": { "07:00": 21.5, "23:00": 18 } },
 *         "buero": {
 *           "sensor": "28.0500FAFF6677C6",
 *           "relays": [ { "rom": "29.0500FAFF6677FB", "pin": 1 } ],
 *           "workday": { "07:00": 20.5, "17:00": 18 },
 *           "weekend": { "00:00": 17 } } } } }
 *
 * Options (all but rooms optional; any of the ones marked * can also
 * be set per room, in its entry):
 *   mode         "shadow" (default): decides and logs, switches nothing -
 *                to run next to another heating control until trusted;
 *                "on": switches the relays; "off": everything off.
 *                heating/mode changes it, kept over a restart
 *   holiday_state  German state for the public holidays ("BW", "BY",
 *                ...); "" the nationwide ones only
 *   days_off     more weekend days: [ "2026-12-24", "2026-12-28..2026-12-31" ]
 *   hysteresis*  K, 0.2: on below target - it, off at target + it
 *   min_switch*  minutes a relay stays on or off at least, 5 (not for
 *                window, sensor failure, mode)
 *   max_on*      minutes on in a row at most, 240; then off for pause*,
 *                20 (a sensor stuck too low cannot heat for ever)
 *   preheat*     minutes a warmer zone starts early, 30: warm when the
 *                time of the profile comes
 *   away_decrease*  K less while nobody is at home (fritzbox/home 0) for
 *                away_after minutes, 30; 2. Only in presence_day,
 *                "08:00-22:00": at night everybody is asleep, phones
 *                or not, and the morning warms up as the profile says
 *   vacation_decrease*  K less while heating/vacation is 1 (or
 *                presence/vacation of presence.js, with
 *                follow_vacation true, the default); 4
 *   absent_decrease*  K less while a room is set absent
 *                (heating/<room>/absent), 3: a room not in use, all day;
 *                with vacation or away the larger decrease counts
 *   frost*       °C never below, 12 (as long as the relays work)
 *   boost*       { "kelvin": 2, "minutes": 60 }: heating/<room>/boost
 *                heats until target + kelvin is reached, or the
 *                temperature at its start + kelvin if that is more (in
 *                the evening the target is often far below), also with
 *                control pwm: no forecast, no early_off
 *   window       true: an open window (the sensor's detection, see
 *                ds1820) switches the room off while open
 *   recover*     30: closed again, no heating for twice as long as it
 *                was open, at most that many minutes (why recover); the
 *                air warms again from walls and floor, heat started now
 *                would come when the room is warm anyway (underfloor).
 *                Not more than 1 K below the target, nor for a boost
 *   windows      per room, more windows and doors of it: contacts
 *                { "rom": "29.0B01F4FE66779B", "pin": 5, "open": 1,
 *                "delay": 60 } - open while the input's level is
 *                "open" (1 by default) for "delay" seconds (60: not
 *                someone walking through), the pin needs a role (it is
 *                read from ow.pins(), no bus access); or another
 *                sensor's detection, its ROM as a string
 *   control*     "hysteresis" (default): on below target - hysteresis, off at
 *                target + it; "pwm": for an underfloor heating, which
 *                gives its heat hours later - each pwm_cycle minutes (60)
 *                the room heats a part of it: (target - early_off - the
 *                temperature expected in lag minutes) * gain, the
 *                expected one the temperature now plus its trend of the
 *                last trend minutes (60) over lag (90); gain 1: 1 K below
 *                heats the whole cycle, 0.25 K a quarter. Less than half
 *                of pwm_min (10) minutes is none, less than it pwm_min.
 *                A new target starts a new cycle at once
 *   early_off*   K, 0: heats to that much below the target only (the
 *                band of hysteresis moves down) - an underfloor heating
 *                gives off heat for a long time after it stops
 *   preheat_outside*  { "base": 60, "per_k": 5, "ref": 10, "min": 60,
 *                "max": 180 }: preheat by the forecast instead,
 *                base + per_k * (ref - the coldest hour until the
 *                zone), within min and max; preheat without a forecast
 *   season       { "off": 15, "on": 13 }: no heating ("summer", frost
 *                guard and boost still work) while the mean of the next
 *                24 hours of the forecast is above off, again below on;
 *                decided at the start and at 05:00 each day. false: no
 *                season. Needs weather/hourly of weather.js
 *   solar*       { "less": 0.5, "full": 300, "hours": 4 }: sun forecast
 *                for a room it warms (south windows): the target is up
 *                to less K lower while the mean sun of the next hours
 *                (weather/hourly, W/m²) is high, all of less from full
 *                W/m² on, in steps of 0.1 K. An underfloor heating
 *                gives its heat hours later, when the sun warms the room
 *                anyway. Not for boost, summer and frost; null: none
 *   cycle        minutes of a cycle of a relay with a factor, 10: while
 *                the room heats it is on factor * cycle of each
 *   time_shift_min  moves the clock of the script, for tests only
 *
 * A profile is { "HH:MM": °C, ... }: from that time on. Before the
 * first time of the day the last one of the day before holds (its own
 * profile). A room without a profile for the day type uses the other.
 *
 * Files:
 *   heating/<room>/target   the temperature it heats to now
 *   heating/<room>/boost    write minutes (and K): "60", "90 3"; "1" the
 *                           boost option, "0" ends it; reads the minutes
 *                           left
 *   heating/<room>/absent   write "1" (until "0"), minutes ("120") or
 *                           a time ("17:30", the next one): the room is
 *                           not in use, absent_decrease K less (why
 *                           absent); reads 1/0. Kept over a restart
 *   heating/vacation        1/0, kept over a restart
 *   heating/mode            on, shadow or off, kept over a restart
 *   heating/state           all of it as JSON, for the Heating tab of
 *                           the web page; its "controls" are the files
 *                           the page may write
 *   status/heating          a line per room
 * Kept over a reload of the script (a deploy) and a restart, in the
 * option _state (saved with the config, hidden on the settings page):
 * today's minutes on, a running boost, the readings of the trend.
 * Events: "heating room=wohnzimmer on=1 temp=20.69 target=21.00
 * why=profile" when a relay of the room goes on or off (shadow=1 in
 * shadow mode), "heating room=... target=21.50 why=..." when the
 * target changes. why: profile, preheat, boost, away, absent, vacation, frost,
 * window, recover, max_on, sensor, mode, summer, solar.
 *
 * Learning data, from the first relay of a room as it really is (also
 * in shadow mode, when another control drives it):
 *   "heating room=... phase=on temp=20.10 target=21.00 outside=3.2"
 *   "heating room=... phase=off minutes=95 temp=20.90 rise=0.80
 *    reached=80 outside=2.9" (reached: minutes until the target, - not)
 *   "heating room=... overshoot=0.40 peak=21.30 after=45 outside=2.8"
 *    when the room is 0.2 K below its peak again, at most 8 h after off
 */

/* the options, with their defaults, for the settings page and the
   files below settings/plugins/jsengine/heating/options. All but
   rooms and mode can be set per room as well, in its entry */
var OPTIONS = {
	mode: { default: "shadow", type: "string", enum: [ "shadow", "on", "off" ],
		doc: "shadow decides and logs only, on switches, off keeps all off" },
	holiday_state: { default: "", type: "string", doc: "German state for the public holidays, BW, BY, ...; nationwide only when empty" },
	days_off: { default: [], type: "json", doc: "more weekend days: [\"2026-12-24\", \"2026-12-28..2026-12-31\"]" },
	rooms: { default: {}, type: "json", web: false, tree: true, doc: "the rooms: sensor, relays, workday and weekend profiles, own settings" },
	hysteresis: { default: 0.2, type: "number", min: 0, max: 2, unit: "K", doc: "on below target - it, off at target + it" },
	min_switch: { default: 5, type: "number", min: 0, unit: "min", doc: "a relay stays on or off that long at least" },
	max_on: { default: 240, type: "number", min: 1, unit: "min", doc: "on in a row at most, then a pause" },
	pause: { default: 20, type: "number", min: 0, unit: "min", doc: "off after max_on" },
	preheat: { default: 30, type: "number", min: 0, unit: "min", doc: "a warmer zone starts that early" },
	preheat_outside: {
		base: { default: 60, type: "number", min: 0, unit: "min", doc: "preheat at ref outside (only with a forecast and when set)" },
		per_k: { default: 5, type: "number", min: 0, unit: "min/K", doc: "more per K colder than ref" },
		ref: { default: 10, type: "number", unit: "°C", doc: "the outside temperature of base" },
		min: { default: 60, type: "number", min: 0, unit: "min", doc: "preheat at least" },
		max: { default: 180, type: "number", min: 0, unit: "min", doc: "preheat at most" },
	},
	solar: {
		less: { default: 0.5, type: "number", min: 0, max: 3, unit: "K", doc: "sun forecast: the target at most that much lower (only when set)" },
		full: { default: 300, type: "number", min: 1, unit: "W/m²", doc: "the mean sun of all of less" },
		hours: { default: 4, type: "number", min: 1, max: 24, unit: "h", doc: "the hours ahead the mean is of" },
	},
	control: { default: "hysteresis", type: "string", enum: [ "hysteresis", "pwm" ],
		doc: "hysteresis: on/off around the target; pwm: a part of each cycle by the expected temperature (underfloor)" },
	pwm_cycle: { default: 60, type: "number", min: 10, unit: "min", doc: "pwm: the cycle" },
	gain: { default: 1, type: "number", min: 0.1, max: 10, unit: "1/K", doc: "pwm: share of the cycle per K below" },
	pwm_min: { default: 10, type: "number", min: 0, unit: "min", doc: "pwm: on at least that long, less than half of it none" },
	lag: { default: 90, type: "number", min: 0, unit: "min", doc: "pwm: how far ahead the trend is taken" },
	trend: { default: 60, type: "number", min: 10, unit: "min", doc: "pwm: the trend over that long" },
	early_off: { default: 0, type: "number", min: 0, max: 2, unit: "K", doc: "heat to that much below the target only: the floor brings the rest" },
	season: {
		off: { default: 15, type: "number", unit: "°C", doc: "no heating while the next 24 h average above it" },
		on: { default: 13, type: "number", unit: "°C", doc: "heating again below it" },
	},
	presence_day: { default: "08:00-22:00", type: "string", doc: "when nobody at home lowers the target" },
	away_after: { default: 30, type: "number", min: 0, unit: "min", doc: "nobody at home that long first" },
	away_decrease: { default: 2, type: "number", min: 0, unit: "K", doc: "less while nobody is at home" },
	vacation_decrease: { default: 4, type: "number", min: 0, unit: "K", doc: "less on vacation" },
	follow_vacation: { default: true, type: "bool", doc: "presence/vacation of presence.js counts as well" },
	vacation: { default: false, type: "bool", doc: "on vacation (heating/vacation)" },
	absent_decrease: { default: 3, type: "number", min: 0, unit: "K", doc: "less while a room is set absent (not in use)" },
	absent: { default: {}, type: "json", web: false, doc: "rooms set absent: room -> until (ms, 0: until ended); set by heating/<room>/absent" },
	frost: { default: 12, type: "number", unit: "°C", doc: "never below" },
	boost: {
		kelvin: { default: 2, type: "number", min: 0, max: 10, unit: "K", doc: "more for a boost: above the target, or above the temperature at its start if that is higher" },
		minutes: { default: 60, type: "number", min: 1, unit: "min", doc: "a boost of 1 lasts that long" },
	},
	window: { default: true, type: "bool", doc: "an open window or door switches the room off" },
	recover: { default: 30, type: "number", min: 0, max: 240, unit: "min", doc: "after a window or door was open: no heating for twice as long as it was open, at most that long (the air warms again from the walls and the floor); not when more than 1 K below the target" },
	cycle: { default: 10, type: "number", min: 2, unit: "min", doc: "the cycle of a relay with a factor" },
};

const ACT_PERIODIC_SECOND = 4;
const MIN_MS = 60 * 1000;

/* room -> its state */
let st = {};
let vacation_own = false;
/* room -> absent until (ms), 0: until ended */
let absent = {};
let loaded = false;
/* fritzbox/home 0 since (ms), null: at home or unknown */
let away_since = null;
let last_status = 0;
/* the last second the on-times were counted, and the day of them */
let last_tick = 0;
let tick_day = "";
let restored = false;
/* the mode of the last second: a new one drives the relays anew */
let last_mode = null;

/* the time; time_shift_min moves it, for tests only */
function now()
{
	return Date.now() + num(opt("time_shift_min", 0), 0) * MIN_MS;
}

function opt(key, def)
{
	const v = ow.config(key);
	return v === null || v === undefined ? def : v;
}

function rooms()
{
	const r = opt("rooms", {});
	return r && typeof r == "object" && !Array.isArray(r) ? r : {};
}

/* a room's own setting, else the one of all, else def */
function ropt(room, key, def)
{
	const r = rooms()[room];
	if (r && r[key] !== undefined && r[key] !== null)
		return r[key];
	return opt(key, def);
}

function num(v, def)
{
	const n = Number(v);
	return isFinite(n) ? n : def;
}

function mode()
{
	const m = opt("mode", "shadow");
	return m == "on" || m == "off" ? m : "shadow";
}

/* --- days --- */

function ymd(d)
{
	return d.getFullYear() + "-" + ("0" + (d.getMonth() + 1)).slice(-2) + "-" + ("0" + d.getDate()).slice(-2);
}

function easter(y)
{
	const a = y % 19, b = Math.floor(y / 100), c = y % 100;
	const d = Math.floor(b / 4), e = b % 4, f = Math.floor((b + 8) / 25);
	const g = Math.floor((b - f + 1) / 3), h = (19 * a + b - d - g + 15) % 30;
	const i = Math.floor(c / 4), k = c % 4, l = (32 + 2 * e + 2 * i - h - k) % 7;
	const m = Math.floor((a + 11 * h + 22 * l) / 451);
	const month = Math.floor((h + l - 7 * m + 114) / 31), day = (h + l - 7 * m + 114) % 31 + 1;
	return new Date(y, month - 1, day, 12);
}

/* the German public holidays of the year, as "YYYY-MM-DD" */
function holidays(y)
{
	const state = String(opt("holiday_state", "")).toUpperCase();
	const e = easter(y);
	const rel = n => ymd(new Date(e.getFullYear(), e.getMonth(), e.getDate() + n, 12));
	const d = (m, day) => ymd(new Date(y, m - 1, day, 12));
	let h = [ d(1, 1), rel(-2), rel(1), d(5, 1), rel(39), rel(50), d(10, 3), d(12, 25), d(12, 26) ];
	const add = (states, day) => { if (states.includes(state)) h.push(day); };
	add([ "BW", "BY", "ST" ], d(1, 6));
	add([ "BE", "MV" ], d(3, 8));
	add([ "BW", "BY", "HE", "NW", "RP", "SL" ], rel(60));
	add([ "SL" ], d(8, 15));
	add([ "TH" ], d(9, 20));
	add([ "BB", "HB", "HH", "MV", "NI", "SN", "ST", "SH", "TH" ], d(10, 31));
	add([ "BW", "BY", "NW", "RP", "SL" ], d(11, 1));
	// Buss- und Bettag: the Wednesday before November 23
	const n22 = new Date(y, 10, 22, 12);
	add([ "SN" ], ymd(new Date(y, 10, 22 - (n22.getDay() + 4) % 7, 12)));
	return h;
}

function days_off()
{
	let list = opt("days_off", []);
	if (typeof list == "string")
		list = list.split(/[\s,]+/);
	return Array.isArray(list) ? list : [];
}

/* "workday" or "weekend" for the day of d */
function day_type(d)
{
	const wd = d.getDay();
	if (wd == 0 || wd == 6)
		return "weekend";
	const s = ymd(d);
	if (holidays(d.getFullYear()).includes(s))
		return "weekend";
	for (const part of days_off()) {
		const [ a, b ] = String(part).split("..");
		if (s == a || (b && s >= a && s <= b))
			return "weekend";
	}
	return "workday";
}

/* --- a room not in use --- */

function absent_save()
{
	ow.config_set("absent", absent);
}

/* set absent, and still: a timed one ended is taken away */
function absent_of(room, ms)
{
	if (!(room in absent))
		return false;
	const u = absent[room];
	if (u > 0 && u <= ms) {
		delete absent[room];
		absent_save();
		ow.event("heating room=" + room + " absent=0");
		return false;
	}
	return true;
}

/* "1", "0", minutes or "HH:MM": the end in ms (0: open), -1 for "0",
   null for a bad one */
function absent_until(v, ms)
{
	if (v == "0")
		return -1;
	if (v == "1")
		return 0;
	const m = hhmm_min(v);
	if (m !== null) {
		const d = new Date(ms);
		d.setHours(Math.floor(m / 60), m % 60, 0, 0);
		let t = d.getTime();
		if (t <= ms)
			t += 24 * 60 * MIN_MS;
		return t;
	}
	const n = Number(v);
	if (!/^\d+$/.test(v) || n < 1 || n > 14 * 24 * 60)
		return null;
	return ms + n * MIN_MS;
}

/* --- the profile --- */

function hhmm_min(s)
{
	const m = /^(\d{1,2}):(\d{2})$/.exec(String(s).trim());
	return m && +m[1] < 24 && +m[2] < 60 ? +m[1] * 60 + +m[2] : null;
}

function hhmm(m)
{
	return ("0" + Math.floor(m / 60)).slice(-2) + ":" + ("0" + m % 60).slice(-2);
}

/* the zones of a room for a day type, [[minute, °C], ...] in order */
function zones(room, type)
{
	const r = rooms()[room] || {};
	let p = r[type];
	if (!p || typeof p != "object")
		p = r[type == "weekend" ? "workday" : "weekend"];
	let out = [];
	if (p && typeof p == "object")
		for (const k of Object.keys(p)) {
			const m = hhmm_min(k), t = Number(p[k]);
			if (m !== null && isFinite(t))
				out.push([ m, t ]);
		}
	return out.sort((a, b) => a[0] - b[0]);
}

/* the profile's temperature at ms, and the next zone (minute, °C,
   minutes until it) within the day or early tomorrow */
function profile_at(room, ms)
{
	const d = new Date(ms);
	const m = d.getHours() * 60 + d.getMinutes();
	const today = zones(room, day_type(d));
	const yday = zones(room, day_type(new Date(ms - 24 * 60 * MIN_MS)));
	const tomorrow = zones(room, day_type(new Date(ms + 24 * 60 * MIN_MS)));
	let cur = yday.length ? yday[yday.length - 1][1] : null;
	let next = null;
	for (const z of today) {
		if (z[0] <= m)
			cur = z[1];
		else if (!next)
			next = { m: z[0], t: z[1], in: z[0] - m };
	}
	if (cur === null && today.length)
		cur = today[today.length - 1][1];
	if (!next && tomorrow.length)
		next = { m: tomorrow[0][0], t: tomorrow[0][1], in: tomorrow[0][0] + 24 * 60 - m };
	return { t: cur, next: next };
}

/* --- inputs --- */

function home()
{
	const v = ow.file_read("fritzbox/home");
	if (v === null)
		return null;
	const s = String(v).trim();
	return s == "1" ? 1 : s == "0" ? 0 : null;
}

function vacation()
{
	if (vacation_own)
		return true;
	if (opt("follow_vacation", true) === false)
		return false;
	const v = ow.file_read("presence/vacation");
	return v !== null && String(v).trim() == "1";
}

/* within "HH:MM-HH:MM" (over midnight too) */
function in_span(spec, m)
{
	const p = String(spec).split("-");
	const a = hhmm_min(p[0]), b = hhmm_min(p[1] || "");
	if (a === null || b === null)
		return true;
	return a <= b ? m >= a && m < b : m >= a || m < b;
}

/* --- the forecast of weather.js --- */

let fc = null;          /* {fetched, hours: [[unix s, °C, W/m²], ...]} */
let fc_read = 0;
let summer = false;
let season_day = "";

/* weather/hourly, read again every 5 minutes */
function forecast(ms)
{
	if (fc_read && ms - fc_read < 5 * MIN_MS && ms >= fc_read)
		return fc;
	fc_read = ms;
	const v = ow.file_read("weather/hourly");
	let j = null;
	try {
		j = v ? JSON.parse(v) : null;
	} catch (e) {
		j = null;
	}
	fc = j && Array.isArray(j.hours) ? j : null;
	return fc;
}

/* the forecast's hours from ms on for h hours: [°C, ...] */
function hours_ahead(ms, h)
{
	const f = forecast(ms);
	if (!f)
		return [];
	const from = ms / 1000 - 3600, to = ms / 1000 + h * 3600;
	return f.hours.filter(x => x[0] > from && x[0] < to && typeof x[1] == "number").map(x => x[1]);
}

/* the mean sun (W/m²) of the forecast's next h hours, null without */
function sun_ahead(ms, h)
{
	const f = forecast(ms);
	if (!f)
		return null;
	const from = ms / 1000 - 3600, to = ms / 1000 + h * 3600;
	return mean(f.hours.filter(x => x[0] > from && x[0] < to && typeof x[2] == "number").map(x => x[2]));
}

/* K less for the sun to come, 0 without the option or a forecast */
function solar_of(room, ms)
{
	const so = ropt(room, "solar", null);
	if (!so || typeof so != "object")
		return 0;
	const sun = sun_ahead(ms, num(so.hours, 4));
	if (sun === null)
		return 0;
	const k = num(so.less, 0.5) * Math.max(0, Math.min(1, sun / Math.max(1, num(so.full, 300))));
	// steps: a new target is a new pwm cycle
	return Math.round(k * 10) / 10;
}

/* the outside temperature now, null without a forecast for it */
function outside_now(ms)
{
	const h = hours_ahead(ms, 0);
	return h.length ? h[h.length - 1] : null;
}

function mean(a)
{
	return a.length ? a.reduce((x, y) => x + y, 0) / a.length : null;
}

/* summer or not, at the start and each day at 05:00 */
function season(ms)
{
	const so = opt("season", { off: 15, on: 13 });
	if (so === false || !so || typeof so != "object") {
		summer = false;
		return;
	}
	const d = new Date(ms);
	const day = ymd(d);
	if (season_day == day || (season_day && d.getHours() < 5))
		return;
	const next = hours_ahead(ms, 24);
	// half a day of forecast at least, else as it was
	if (next.length < 12)
		return;
	season_day = day;
	const m = mean(next);
	const was = summer;
	if (!summer && m > num(so.off, 15))
		summer = true;
	else if (summer && m < num(so.on, 13))
		summer = false;
	if (summer != was || !season_logged) {
		season_logged = true;
		ow.event("heating season=" + (summer ? "summer" : "heating") + " mean=" + m.toFixed(1));
	}
}
let season_logged = false;

/* the preheat minutes of a room for a zone in m minutes */
function preheat_of(room, ms, m)
{
	const fixed = num(ropt(room, "preheat", 30), 30);
	const po = ropt(room, "preheat_outside", null);
	if (!po || typeof po != "object")
		return fixed;
	const h = hours_ahead(ms, Math.max(1, m / 60));
	if (!h.length)
		return fixed;
	const lo = Math.min(...h);
	const v = num(po.base, 60) + num(po.per_k, 5) * (num(po.ref, 10) - lo);
	return Math.round(Math.max(num(po.min, 60), Math.min(num(po.max, 180), v)));
}

/* source key -> open since (ms), for the delay of a contact */
let contact_since = {};

/* the window sources of a room that are open now: names */
function windows_open(room, ms, sen, temps, pins)
{
	let open = [];
	if (sen && sen.window)
		open.push(sen.name || sen.rom);
	const list = ropt(room, "windows", []);
	if (!Array.isArray(list))
		return open;
	for (const w of list) {
		if (typeof w == "string") {
			const t = temps.find(x => x.rom.toUpperCase() == w.toUpperCase());
			if (t && t.window && !open.includes(t.name || t.rom))
				open.push(t.name || t.rom);
			continue;
		}
		if (!w || typeof w.rom != "string" || !Number.isInteger(w.pin))
			continue;
		const k = w.rom.toUpperCase() + "/" + w.pin;
		const p = pins[k];
		const is_open = p !== undefined && p.on == (num(w.open, 1) != 0);
		if (!is_open) {
			delete contact_since[k];
			continue;
		}
		if (contact_since[k] === undefined)
			contact_since[k] = ms;
		if (ms - contact_since[k] >= num(w.delay, 60) * 1000)
			open.push(p.name || k);
	}
	return open;
}

/* the room's sensor as last read: {temp, window, stale} or null */
function sensor(room, temps)
{
	const rom = String(ropt(room, "sensor", "")).toUpperCase();
	for (const t of temps)
		if (t.rom.toUpperCase() == rom)
			return t;
	return null;
}

/* the room's temperature for a boost to start from, null unknown */
function boost_base_of(room)
{
	const s = state_of(room);
	if (typeof s.temp == "number")
		return s.temp;
	const sen = sensor(room, ow.temps() || []);
	return sen && typeof sen.temp == "number" && !sen.stale ? sen.temp : null;
}

/* --- deciding --- */

/* the target of a room now, and why */
function target(room, ms, s)
{
	const p = profile_at(room, ms);
	if (p.t === null)
		return { t: null, why: "profile" };
	let t = p.t, why = "profile";
	s.preheat = p.next && p.next.t > t ? preheat_of(room, ms, p.next.in) : null;
	if (s.preheat !== null && p.next.in <= s.preheat) {
		t = p.next.t;
		why = "preheat";
	}
	if (s.boost_until > ms) {
		// above the target, or above the room as it was when the boost
		// began: a boost in the evening, the target far below, heats too
		const base = typeof s.boost_base == "number" ? Math.max(t, s.boost_base) : t;
		return { t: base + s.boost_k, why: "boost" };
	}
	if (summer)
		return { t: num(ropt(room, "frost", 12), 12), why: "summer" };
	s.solar = solar_of(room, ms);
	if (s.solar > 0) {
		t -= s.solar;
		why = "solar";
	}
	// the largest of vacation, nobody at home and the room not in use
	let dec = 0, dwhy = null;
	if (vacation()) {
		dec = num(ropt(room, "vacation_decrease", 4), 4);
		dwhy = "vacation";
	} else if (away_since !== null) {
		const d = new Date(ms);
		const m = d.getHours() * 60 + d.getMinutes();
		const after = num(ropt(room, "away_after", 30), 30);
		if (in_span(ropt(room, "presence_day", "08:00-22:00"), m) && ms - away_since >= after * MIN_MS) {
			dec = num(ropt(room, "away_decrease", 2), 2);
			dwhy = "away";
		}
	}
	if (absent_of(room, ms)) {
		const a = num(ropt(room, "absent_decrease", 3), 3);
		if (dwhy === null || a > dec) {
			dec = a;
			dwhy = "absent";
		}
	}
	if (dwhy !== null) {
		t -= dec;
		why = dwhy;
	}
	const frost = num(ropt(room, "frost", 12), 12);
	if (t < frost) {
		t = frost;
		why = "frost";
	}
	return { t: t, why: why };
}

function relays(room)
{
	const r = ropt(room, "relays", []);
	return Array.isArray(r) ? r.filter(x => x && typeof x.rom == "string" && Number.isInteger(x.pin)) : [];
}

function state_of(room)
{
	if (!st[room])
		st[room] = { on: false, since: 0, pause_until: 0, boost_until: 0, boost_k: 0, boost_base: null,
			target: null, why: "", temp: null, hum: null, window: false, windows: [], sub: {},
			win_since: 0, recover_until: 0,
			on_ms: 0, preheat: null, phase: null, after: null, solar: 0,
			hist: [], cyc_start: 0, cyc_target: null, cyc_on: 0, duty: null, pred: null, slope: null };
	return st[room];
}

/* The state that a reload of the script (a deploy) or a restart of
   in10dfs would lose: today's minutes on, a boost, the readings of the
   trend. Kept each minute in the option _state, saved with the config
   (and on stop), so it survives both; hidden on the settings page. */
const STATE_KEY = "_state";

function save_state(ms)
{
	let r = {};
	for (const room of Object.keys(st)) {
		const s = st[room];
		r[room] = { on_ms: Math.round(s.on_ms),
			boost_until: s.boost_until > ms ? s.boost_until : 0, boost_k: s.boost_k,
			boost_base: s.boost_until > ms ? s.boost_base : null,
			hist: s.hist.map(x => [ Math.round(x[0] / 1000), Math.round(x[1] * 100) / 100 ]) };
	}
	ow.config_set(STATE_KEY, { day: tick_day, at: Math.round(ms / 1000), rooms: r });
}

function restore_state(ms, day)
{
	const v = ow.config(STATE_KEY);
	if (!v || typeof v != "object" || !v.rooms || typeof v.rooms != "object")
		return;
	const names = Object.keys(rooms());
	for (const room of Object.keys(v.rooms)) {
		const o = v.rooms[room];
		if (!names.includes(room) || !o || typeof o != "object")
			continue;
		const s = state_of(room);
		if (v.day == day && isFinite(o.on_ms))
			s.on_ms = Math.max(0, +o.on_ms);
		if (isFinite(o.boost_until) && o.boost_until > ms && isFinite(o.boost_k)) {
			s.boost_until = +o.boost_until;
			s.boost_k = +o.boost_k;
			s.boost_base = isFinite(o.boost_base) && o.boost_base !== null ? +o.boost_base : null;
		}
		if (Array.isArray(o.hist))
			s.hist = o.hist.filter(x => Array.isArray(x) && isFinite(x[0]) && isFinite(x[1])
				&& x[0] * 1000 <= ms).map(x => [ x[0] * 1000, +x[1] ]);
	}
	// today's minutes go on, not from 0
	if (v.day == day)
		tick_day = day;
}

/* a relay to on/off, in mode on only; remembered for the cycle */
function drive(room, s, r, on)
{
	const k = r.rom + "/" + r.pin;
	if (s.sub[k] === on)
		return;
	s.sub[k] = on;
	if (mode() == "shadow")
		return;
	if (!ow.pin_switch(r.rom, r.pin, on ? ow.ON : ow.OFF))
		ow.log("heating: cannot switch " + k);
}

/* the relays as the room heats or not; one with a factor is on that
   part of each cycle */
function apply(room, s, ms)
{
	const cyc = Math.max(2, num(opt("cycle", 10), 10)) * MIN_MS;
	for (const r of relays(room)) {
		let on = s.on;
		const f = num(r.factor, 1);
		if (on && f < 1)
			on = ((ms - s.since) % cyc) < f * cyc;
		drive(room, s, r, on);
	}
}

/* the relays as they really are, every minute in mode on: another
   control (or a hand) switched one */
function reassert(room, s)
{
	if (mode() != "on")
		return;
	let state = {};
	for (const p of ow.pins() || [])
		state[p.rom + "/" + p.pin] = !!p.on;
	for (const r of relays(room)) {
		const k = r.rom + "/" + r.pin;
		if (k in state && s.sub[k] !== undefined && state[k] != s.sub[k]) {
			delete s.sub[k];
		}
	}
}

function fmt(v)
{
	return v === null || v === undefined ? "-" : Number(v).toFixed(2);
}

/* the readings of the room, one a minute, for its trend */
function remember(room, s, ms, temp)
{
	if (temp === null)
		return;
	if (!s.hist.length || ms - s.hist[s.hist.length - 1][0] >= MIN_MS)
		s.hist.push([ ms, temp ]);
	const keep = (num(ropt(room, "trend", 60), 60) + 5) * MIN_MS;
	while (s.hist.length && ms - s.hist[0][0] > keep)
		s.hist.shift();
}

/* K per hour over the last mins minutes, least squares; null without
   half of that time of readings */
function slope_of(s, ms, mins)
{
	const pts = s.hist.filter(x => ms - x[0] <= mins * MIN_MS);
	if (pts.length < 3 || pts[pts.length - 1][0] - pts[0][0] < mins * MIN_MS / 2)
		return null;
	const n = pts.length;
	const mx = pts.reduce((a, x) => a + x[0], 0) / n, my = pts.reduce((a, x) => a + x[1], 0) / n;
	let sxy = 0, sxx = 0;
	for (const x of pts) {
		sxy += (x[0] - mx) * (x[1] - my);
		sxx += (x[0] - mx) * (x[0] - mx);
	}
	return sxx > 0 ? sxy / sxx * 60 * MIN_MS : null;
}

/* pwm: on for a part of each cycle, worked out at its start */
function pwm(room, s, ms, temp, tg)
{
	const cyc = Math.max(10, num(ropt(room, "pwm_cycle", 60), 60)) * MIN_MS;
	if (!(s.cyc_start === 0 || ms - s.cyc_start >= cyc || ms < s.cyc_start || tg.t !== s.cyc_target))
		return ms - s.cyc_start < s.cyc_on;
	const e = tg.why == "summer" || tg.why == "frost" ? 0 : num(ropt(room, "early_off", 0), 0);
	const lag = num(ropt(room, "lag", 90), 90);
	const sl = slope_of(s, ms, num(ropt(room, "trend", 60), 60));
	// the trend counts at most 1 K either way
	const pred = temp + (sl === null ? 0 : Math.max(-1, Math.min(1, sl * lag / 60)));
	const duty = Math.max(0, Math.min(1, (tg.t - e - pred) * num(ropt(room, "gain", 1), 1)));
	const pmin = num(ropt(room, "pwm_min", 10), 10) * MIN_MS;
	let on = duty * cyc;
	if (on < pmin / 2)
		on = 0;
	else if (on < pmin)
		on = pmin;
	s.cyc_start = ms;
	s.cyc_target = tg.t;
	s.cyc_on = on;
	s.duty = duty;
	s.pred = pred;
	s.slope = sl;
	ow.event("heating room=" + room + " cycle on_min=" + Math.round(on / MIN_MS) + " duty=" + duty.toFixed(2)
		+ " temp=" + fmt(temp) + " pred=" + fmt(pred) + " slope=" + (sl === null ? "-" : sl.toFixed(2))
		+ " target=" + fmt(tg.t) + (mode() == "shadow" ? " shadow=1" : ""));
	return on > 0;
}

function check(room, ms, temps, pins)
{
	const s = state_of(room);
	const sen = sensor(room, temps);
	const tg = target(room, ms, s);
	const hyst = num(ropt(room, "hysteresis", 0.2), 0.2);
	const min_sw = num(ropt(room, "min_switch", 5), 5) * MIN_MS;
	const max_on = num(ropt(room, "max_on", 240), 240) * MIN_MS;
	const pause = num(ropt(room, "pause", 20), 20) * MIN_MS;
	const temp = sen && !sen.stale ? sen.temp : null;

	if (tg.t !== s.target)
		ow.event("heating room=" + room + " target=" + fmt(tg.t) + " why=" + tg.why
			+ (mode() == "shadow" ? " shadow=1" : ""));
	s.target = tg.t;
	s.why = tg.why;
	s.temp = temp;
	remember(room, s, ms, temp);
	s.hum = sen && !sen.stale && sen.hum !== null && sen.hum !== undefined ? sen.hum : null;
	const win = opt("window", true) !== false ? windows_open(room, ms, sen, temps, pins) : [];
	if ((win.length > 0) != s.window)
		ow.event("heating room=" + room + " window=" + (win.length ? 1 : 0)
			+ (win.length ? " by=" + win.join(",").replace(/\s/g, "_") : "")
			+ (mode() == "shadow" ? " shadow=1" : ""));
	if (win.length > 0 && !s.window)
		s.win_since = ms;
	// closed again: the room warms up by itself for a while
	if (win.length == 0 && s.window && s.win_since) {
		const hold = Math.min(num(ropt(room, "recover", 30), 30) * MIN_MS, 2 * (ms - s.win_since));
		s.recover_until = hold > 0 ? ms + hold : 0;
		if (hold >= MIN_MS)
			ow.event("heating room=" + room + " recover=" + Math.round(hold / MIN_MS)
				+ (mode() == "shadow" ? " shadow=1" : ""));
	}
	s.window = win.length > 0;
	s.windows = win;

	let want = s.on, why = tg.why, force = false, timed = false;
	const use_pwm = ropt(room, "control", "hysteresis") == "pwm";
	if (mode() == "off") {
		want = false; why = "mode"; force = true;
	} else if (temp === null || tg.t === null) {
		want = false; why = "sensor"; force = true;
	} else if (s.window) {
		want = false; why = "window"; force = true;
	} else if (s.pause_until > ms) {
		want = false; why = "max_on";
	} else if (s.on && ms - s.since >= max_on) {
		want = false; why = "max_on"; force = true;
		s.pause_until = ms + pause;
	} else if (s.recover_until > ms && tg.why != "boost" && temp >= tg.t - 1) {
		// after a window: what heats now comes when the room is warm again
		want = false; why = "recover"; force = true;
	} else if (tg.why == "boost") {
		// asked for by hand: heats until the boost target is reached,
		// no forecast, no early_off, no waiting for min_switch to start
		if (temp < tg.t)
			want = true;
		else if (temp >= tg.t + hyst)
			want = false;
		timed = want;
		// the cycle is decided anew after the boost
		s.cyc_start = 0;
	} else if (use_pwm) {
		// its own timing: the cycle, pwm_min
		want = pwm(room, s, ms, temp, tg);
		timed = true;
	} else {
		// early_off: the band below the target, the floor brings the rest
		const e = tg.why == "summer" || tg.why == "frost" ? 0 : num(ropt(room, "early_off", 0), 0);
		if (temp < tg.t - e - hyst)
			want = true;
		else if (temp >= tg.t - e + hyst)
			want = false;
	}
	// a forced off ends the cycle: decided anew when it is over
	if (force && use_pwm)
		s.cyc_start = 0;
	if (want != s.on && (force || timed || ms - s.since >= min_sw || s.since == 0)) {
		s.on = want;
		s.since = ms;
		ow.event("heating room=" + room + " on=" + (want ? 1 : 0) + " temp=" + fmt(temp)
			+ " target=" + fmt(tg.t) + " why=" + why + (mode() == "shadow" ? " shadow=1" : ""));
	}
	s.state_why = why;
	apply(room, s, ms);
}

/* --- learning data: the heating phases as the relay really is --- */

function fmt1(v)
{
	return v === null || v === undefined ? "-" : Number(v).toFixed(1);
}

function track(room, s, ms, pins)
{
	const r = relays(room)[0];
	if (!r || s.temp === null)
		return;
	const p = pins[r.rom.toUpperCase() + "/" + r.pin];
	// the real state; without (no role) what we drive, in mode on only
	const on = p !== undefined ? !!p.on : mode() == "on" ? s.on : null;
	if (on === null)
		return;
	const out = outside_now(ms);
	const tail = " outside=" + fmt1(out);
	if (on && !s.phase) {
		if (s.after)
			s.after = null;
		s.phase = { start: ms, t0: s.temp, reached: null };
		ow.event("heating room=" + room + " phase=on temp=" + fmt(s.temp) + " target=" + fmt(s.target) + tail);
	} else if (on && s.phase) {
		if (s.phase.reached === null && s.target !== null && s.temp >= s.target)
			s.phase.reached = Math.round((ms - s.phase.start) / MIN_MS);
	} else if (!on && s.phase) {
		const ph = s.phase;
		s.phase = null;
		ow.event("heating room=" + room + " phase=off minutes=" + Math.round((ms - ph.start) / MIN_MS)
			+ " temp=" + fmt(s.temp) + " rise=" + fmt(s.temp - ph.t0)
			+ " reached=" + (ph.reached === null ? "-" : ph.reached) + tail);
		s.after = { off: ms, t: s.temp, peak: s.temp, peak_at: ms };
	} else if (!on && s.after) {
		const a = s.after;
		if (s.temp > a.peak) {
			a.peak = s.temp;
			a.peak_at = ms;
		}
		// a step or two of the sensor (0.0625 K) is no turn yet
		if (s.temp < a.peak - 0.2 || ms - a.off >= 8 * 60 * MIN_MS) {
			s.after = null;
			ow.event("heating room=" + room + " overshoot=" + fmt(a.peak - a.t) + " peak=" + fmt(a.peak)
				+ " after=" + Math.round((a.peak_at - a.off) / MIN_MS) + tail);
		}
	}
}

/* --- files --- */

function status_text(ms)
{
	let out = "mode " + mode() + ", " + day_type(new Date(ms)) + (vacation() ? ", vacation" : "")
		+ (away_since !== null ? ", nobody at home since " + hhmm(new Date(away_since).getHours() * 60
			+ new Date(away_since).getMinutes()) : "") + "\n";
	const o = outside_now(ms), next = hours_ahead(ms, 24);
	out += "outside " + (o === null ? "unknown (no forecast)" : fmt1(o) + " °C, next 24 h "
		+ fmt1(Math.min(...next)) + " to " + fmt1(Math.max(...next)) + " °C") + ", "
		+ (summer ? "summer: no heating" : "heating season") + "\n";
	for (const room of Object.keys(rooms())) {
		const s = state_of(room);
		const p = profile_at(room, ms);
		out += room + ": " + fmt(s.temp) + " -> " + fmt(s.target) + " °C, " + (s.on ? "on" : "off")
			+ " (" + (s.state_why || s.why) + ")"
			+ (ropt(room, "control", "hysteresis") == "pwm" && s.duty !== null && s.cyc_start ? ", pwm " + Math.round(s.cyc_on / MIN_MS)
				+ " min of the cycle from " + clock(s.cyc_start) + ", expected " + fmt(s.pred) : "")
			+ (s.windows.length ? ", open: " + s.windows.join(", ") : "")
			+ (s.boost_until > ms ? ", boost " + Math.ceil((s.boost_until - ms) / MIN_MS) + " min" : "")
			+ (p.next ? ", next " + hhmm(p.next.m) + " " + p.next.t + " °C" : "") + "\n";
	}
	return out;
}

/* "HH:MM" of a time in ms */
function clock(ms)
{
	const d = new Date(ms);
	return hhmm(d.getHours() * 60 + d.getMinutes());
}

function round(v, n)
{
	return v === null || v === undefined ? null : Number(Number(v).toFixed(n));
}

/* heating/state: everything the Heating tab shows */
function state_json(ms)
{
	const d = new Date(ms);
	const type = day_type(d);
	const h = home();
	let names = {}, real = {};
	for (const p of ow.pins() || []) {
		names[p.rom + "/" + p.pin] = p.name;
		real[p.rom + "/" + p.pin] = !!p.on;
	}
	let out = { mode: mode(), day: type, vacation: vacation_own,
		vacation_other: !vacation_own && vacation(), home: h,
		away_since: away_since === null ? null : clock(away_since),
		boost: { minutes: num((opt("boost", {}) || {}).minutes, 60),
			kelvin: num((opt("boost", {}) || {}).kelvin, 2) },
		rooms: [], controls: [ "heating/mode", "heating/vacation" ] };
	const next = hours_ahead(ms, 24);
	out.outside = { now: round(outside_now(ms), 1), min24: next.length ? Math.min(...next) : null,
		max24: next.length ? Math.max(...next) : null, mean24: round(mean(next), 1),
		summer: summer, forecast: fc !== null };
	// the sensors' names, as the sparklines know them
	let sname = {};
	for (const t of ow.temps() || [])
		sname[String(t.rom).toUpperCase()] = t.name;
	for (const room of Object.keys(rooms())) {
		const s = state_of(room);
		const p = profile_at(room, ms);
		const yday = zones(room, day_type(new Date(ms - 24 * 60 * MIN_MS)));
		const today = zones(room, type);
		const b = ropt(room, "boost", {}) || {};
		out.rooms.push({ name: room, sensor: sname[String(ropt(room, "sensor", "")).toUpperCase()] || null,
			temp: round(s.temp, 2), hum: round(s.hum, 0),
			window: s.window, windows: s.windows, target: round(s.target, 2), why: s.state_why || s.why,
			on: s.on, since: s.since ? clock(s.since) : null,
			preheat: s.preheat, solar: s.solar, early_off: num(ropt(room, "early_off", 0), 0),
			control: ropt(room, "control", "hysteresis"), duty: round(s.duty, 2), pred: round(s.pred, 2),
			slope: round(s.slope, 2),
			cycle_on: s.cyc_start ? Math.round(s.cyc_on / MIN_MS) : null,
			cycle_at: s.cyc_start ? clock(s.cyc_start) : null,
			on_today: Math.round(s.on_ms / MIN_MS),
			absent: room in absent, absent_until: absent[room] > 0 ? clock(absent[room]) : null,
			boost_min: s.boost_until > ms ? Math.ceil((s.boost_until - ms) / MIN_MS) : 0,
			boost_k: s.boost_until > ms ? s.boost_k : num(b.kelvin, 2),
			next: p.next ? { time: hhmm(p.next.m), t: p.next.t } : null,
			start: yday.length ? yday[yday.length - 1][1] : (today.length ? today[today.length - 1][1] : null),
			zones: today.map(z => [ hhmm(z[0]), z[1] ]),
			relays: relays(room).map(r => {
				const k = r.rom + "/" + r.pin;
				return { name: names[k] || k, on: k in real ? real[k] : null,
					want: !!s.sub[k], factor: num(r.factor, 1) };
			}) });
		out.controls.push("heating/" + room + "/boost", "heating/" + room + "/absent");
	}
	return JSON.stringify(out);
}

let files = [];

function files_sync()
{
	let want = [ "status/heating", "heating/state", "heating/vacation", "heating/mode" ];
	for (const room of Object.keys(rooms()))
		want.push("heating/" + room + "/target", "heating/" + room + "/boost", "heating/" + room + "/absent");
	for (const f of files)
		if (!want.includes(f))
			ow.file_remove(f);
	for (const f of want)
		if (!files.includes(f))
			ow.file_add(f, f == "heating/state" ? 16384 : f.startsWith("status/") ? 4096 : 16);
	files = want;
}

function onRead(path)
{
	const ms = now();
	if (path == "status/heating")
		return status_text(ms);
	if (path == "heating/state")
		return state_json(ms);
	if (path == "heating/vacation")
		return vacation_own ? "1\n" : "0\n";
	if (path == "heating/mode")
		return mode() + "\n";
	const m = /^heating\/([^\/]+)\/(target|boost|absent)$/.exec(path);
	if (!m || !(m[1] in rooms()))
		return null;
	if (m[2] == "absent")
		return absent_of(m[1], ms) ? "1\n" : "0\n";
	const s = state_of(m[1]);
	if (m[2] == "target")
		return s.target === null ? "" : s.target.toFixed(2) + "\n";
	return (s.boost_until > ms ? Math.ceil((s.boost_until - ms) / MIN_MS) : 0) + "\n";
}

function onWrite(path, data)
{
	const v = String(data).trim();
	const ms = now();
	if (path == "heating/vacation") {
		if (v != "0" && v != "1")
			return false;
		vacation_own = v == "1";
		ow.config_set("vacation", vacation_own);
		ow.event("heating vacation=" + v);
		return true;
	}
	if (path == "heating/mode") {
		if (v != "on" && v != "shadow" && v != "off")
			return false;
		if (v != mode()) {
			ow.config_set("mode", v);
			ow.event("heating mode=" + v);
		}
		return true;
	}
	const a = /^heating\/([^\/]+)\/absent$/.exec(path);
	if (a) {
		if (!(a[1] in rooms()))
			return false;
		const u = absent_until(v, ms);
		if (u === null)
			return false;
		if (u < 0)
			delete absent[a[1]];
		else
			absent[a[1]] = u;
		absent_save();
		ow.event("heating room=" + a[1] + " absent=" + (u < 0 ? 0 : 1)
			+ (u > 0 ? " until=" + clock(u) : ""));
		return true;
	}
	const m = /^heating\/([^\/]+)\/boost$/.exec(path);
	if (!m || !(m[1] in rooms()))
		return false;
	const room = m[1], s = state_of(room);
	const b = ropt(room, "boost", {}) || {};
	const parts = v.split(/\s+/);
	let mins = Number(parts[0]), k = parts.length > 1 ? Number(parts[1]) : num(b.kelvin, 2);
	if (v == "1")
		mins = num(b.minutes, 60);
	if (!isFinite(mins) || mins < 0 || mins > 24 * 60 || !isFinite(k) || k < 0 || k > 10)
		return false;
	s.boost_until = mins > 0 ? ms + mins * MIN_MS : 0;
	s.boost_k = k;
	// the room now: the boost heats at least k above it
	s.boost_base = mins > 0 ? boost_base_of(room) : null;
	ow.event("heating room=" + room + " boost=" + mins + (mins > 0 ? " kelvin=" + k : ""));
	return true;
}

function onAction(code)
{
	if (code != ACT_PERIODIC_SECOND)
		return 0;
	const ms = now();
	if (!loaded) {
		loaded = true;
		vacation_own = opt("vacation", false) === true;
		const ab = opt("absent", {});
		absent = {};
		if (ab && typeof ab == "object" && !Array.isArray(ab))
			for (const r of Object.keys(ab))
				if (isFinite(ab[r]) && +ab[r] >= 0)
					absent[r] = +ab[r];
	}
	files_sync();
	if (mode() != last_mode) {
		// what shadow mode only noted is not what the relays are
		for (const room of Object.keys(rooms()))
			state_of(room).sub = {};
		last_mode = mode();
	}
	const h = home();
	if (h === 0) {
		if (away_since === null)
			away_since = ms;
	} else {
		away_since = null;
	}
	season(ms);
	const temps = ow.temps() || [];
	let pins = {};
	for (const p of ow.pins() || [])
		pins[p.rom.toUpperCase() + "/" + p.pin] = p;
	const minute = ms - last_status >= MIN_MS;
	// the minutes on of today, from midnight
	const day = ymd(new Date(ms));
	if (!restored) {
		restored = true;
		restore_state(ms, day);
	}
	const dt = last_tick && day == tick_day ? Math.min(ms - last_tick, MIN_MS) : 0;
	for (const room of Object.keys(rooms())) {
		const s = state_of(room);
		if (day != tick_day)
			s.on_ms = 0;
		if (s.on)
			s.on_ms += dt;
		if (minute)
			reassert(room, s);
		check(room, ms, temps, pins);
		track(room, s, ms, pins);
	}
	last_tick = ms;
	tick_day = day;
	if (minute) {
		last_status = ms;
		save_state(ms);
	}
	return 0;
}
