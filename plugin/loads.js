/*
 * loads.js - which devices draw power, from the house meter alone.
 *
 * The meter gives an impulse every 2 Wh (500 per kWh); in10dfs hands
 * each one on as a data point "meter dev=... w=... total=..." (see
 * ACT_EVENT). The time between two impulses is the mean power over
 * that time: 7200 / seconds W, e.g. 103 s at 70 W, 3.6 s at 2 kW.
 *
 * From that:
 *   - steps: the power goes up or down by some amount and stays there
 *     (two intervals in a row at the new level)
 *   - runs: a step up and a matching step down later (within 25 % or
 *     60 W): one device on for that time, with its power
 *   - devices, by the power and length of a run (option "patterns"):
 *       kettle      1.5-3.2 kW for 1-7 min
 *       heater      1.5-3.5 kW for 7-40 min, a heating phase: two of
 *                   them 15-120 min apart are the dishwasher; one with
 *                   motor runs (100-800 W, short) after it the washing
 *                   machine; else it is told as "heater"
 *       fridge      40-150 W for 4-45 min, counted, not told each time
 *       oven        heats up (1.8 kW above the base for 6 min and more),
 *                   then switches on and off (at least 400 W on average
 *                   for 10 min): one run until it draws little for 10
 *                   min; what switches meanwhile is taken as the oven's.
 *                   Two heating phases of the dishwasher need a quiet
 *                   time between them (under 400 W above the base).
 *     anything else from "unknown_w" up is told as "unknown", to find
 *     patterns for it
 *   - own devices (option "devices"), checked first: learned by naming
 *     a run, e.g. echo hairdryer > /mnt/1wire/loads/label names the
 *     last unknown run, "hairdryer 07:12" the run started closest to
 *     then, within 5 min (also one taken for a kettle); the oven or the
 *     dishwasher only get the new name. A device still on (no run yet)
 *     gets the name as well: told and learned by it once it is off. Its power +-15 % and half to twice its
 *     length (+2 min) become the device; naming more runs widens it.
 *   - the base load: the lowest 15 min mean of the day
 *
 * Overlapping devices blur: a kettle during the dishwasher's heating is
 * one step up and one down of its own, but two devices switching in the
 * same minute are one step. The fridge only shows while little else
 * changes, mostly at night.
 *
 * Events:
 *   load name=kettle start=07:02 minutes=3 w=2050 wh=102
 *   load name=dishwasher start=19:10 minutes=118 wh=1040 phases=2
 *   load name=oven start=11:56 minutes=28 wh=804
 *   load name=unknown start=12:00 minutes=25 w=650 wh=270
 *   load label=hairdryer start=12:00 minutes=25 w=650 was=unknown
 *   loads day=2026-12-20 base=85 wh=4612 fridge=31 fridge_min=420
 *
 * Files:
 *   status/loads   the power now, the level, the base, what runs, today
 *   web/loads      a card for the Devices tab
 *   loads/label    write a name to name a run (see above), "-name" to
 *                  forget an own device; read: the own devices and the
 *                  last unknown run
 *
 * Options: see OPTIONS.
 */

var OPTIONS = {
	unknown_w: { default: 500, type: "number", min: 50, unit: "W", doc: "a run of a device not recognised is told from this power on" },
	devices: { default: {}, type: "json", doc: "own devices, learned from loads/label or set by hand: {\"hairdryer\": {\"min_w\": 1600, \"max_w\": 2200, \"min_min\": 2, \"max_min\": 12}}; checked before the built-in ones" },
	oven: { default: { preheat_w: 1800, preheat_min: 6, cycle_w: 400 }, type: "json", doc: "the oven: at least preheat_w W above the base for preheat_min min, then switching on and off, at least cycle_w W on average for 10 min" },
	patterns: { default: {}, type: "json", doc: "other limits per device: {\"kettle\": {\"min_w\": 1800, \"max_min\": 5}}; min_w, max_w, min_min, max_min" },
	dishwasher_gap: { default: [15, 120], type: "json", doc: "minutes between the two heating phases of the dishwasher, [min, max]" },
};

const ACT_INITIALIZED = 2;
const ACT_PERIODIC_SECOND = 4;
const ACT_EVENT = 11;

const STATUS_FILE = "status/loads";
const WEB_FILE = "web/loads";
const STATE_KEY = "_state";
const LABEL_FILE = "loads/label";

const WH_PER_IMP = 2;
// impulses closer than that came queued, at once: one interval
const BUNCH_MS = 800;
// short intervals (high power) are taken together to at least that:
// the time of an impulse is when in10dfs read it, a little late at times
const MIN_IV_MS = 8000;
// a device on longer than that is forgotten (never matched)
const OPEN_MAX_MS = 6 * 3600 * 1000;
const BUCKET_MS = 15 * 60 * 1000;

const DEFAULT_PATTERNS = {
	kettle: { min_w: 1500, max_w: 3200, min_min: 1, max_min: 7 },
	heater: { min_w: 1500, max_w: 3500, min_min: 7, max_min: 40 },
	fridge: { min_w: 40, max_w: 150, min_min: 4, max_min: 45 },
	motor:  { min_w: 100, max_w: 800, min_min: 0.2, max_min: 15 },
};

function opt(key, def)
{
	const v = ow.config(key);
	return v === null || v === undefined ? def : v;
}

function pattern(name)
{
	const p = Object.assign({}, DEFAULT_PATTERNS[name]);
	const o = opt("patterns", {});
	if (o && typeof o == "object" && o[name] && typeof o[name] == "object")
		for (const k of [ "min_w", "max_w", "min_min", "max_min" ])
			if (typeof o[name][k] == "number")
				p[k] = o[name][k];
	return p;
}

function fits(name, w, minutes)
{
	const p = pattern(name);
	return w >= p.min_w && w <= p.max_w && minutes >= p.min_min && minutes <= p.max_min;
}

/* own devices (option "devices"): the one whose power is closest */
function own_device(w, minutes)
{
	const d = opt("devices", {});
	if (!d || typeof d != "object")
		return null;
	let best = null, err = Infinity;
	for (const name in d) {
		const p = d[name];
		if (!p || typeof p != "object" || typeof p.min_w != "number" || typeof p.max_w != "number")
			continue;
		const lo = typeof p.min_min == "number" ? p.min_min : 0;
		const hi = typeof p.max_min == "number" ? p.max_min : Infinity;
		if (w < p.min_w || w > p.max_w || minutes < lo || minutes > hi)
			continue;
		// the device named more often first, then the closest power
		const e = Math.abs(w - (p.min_w + p.max_w) / 2) / (p.n > 0 ? p.n : 1);
		if (e < err) {
			best = name;
			err = e;
		}
	}
	return best;
}

function hhmm(ms)
{
	const d = new Date(ms);
	return String(d.getHours()).padStart(2, "0") + ":" + String(d.getMinutes()).padStart(2, "0");
}

function day_of(ms)
{
	const d = new Date(ms);
	return d.getFullYear() + "-" + String(d.getMonth() + 1).padStart(2, "0") + "-"
		+ String(d.getDate()).padStart(2, "0");
}

/* --- the meter ------------------------------------------------------ */

let last_t = null, last_total = null;
// the interval being built: from t0 to t1 with wh in it
let iv = null;
// the power now, W, and when the last impulse came
let power = null, last_imp = null;

/* an impulse (or several, by the count) at t */
function impulse(t, total)
{
	let wh = WH_PER_IMP;
	if (last_total !== null && total > last_total && total - last_total <= 200)
		wh = total - last_total;
	minute_add(t, last_t === null ? 0 : wh);
	const prev = last_t;
	last_t = t;
	last_total = total;
	if (prev === null)
		return;
	if (iv && t - iv.t1 < BUNCH_MS) {
		// queued: part of the interval before
		iv.t1 = t;
		iv.wh += wh;
		return;
	}
	if (iv)
		interval(iv.t0, iv.t1, iv.wh);
	iv = { t0: prev, t1: t, wh: wh };
}

/* a finished interval, short ones gathered to MIN_IV_MS: its mean power */
let gather = null;
function interval(t0, t1, wh)
{
	if (t1 <= t0)
		return;
	bucket_add(t0, t1, wh);
	last_imp = t1;
	if (gather)
		gather = { t0: gather.t0, t1: t1, wh: gather.wh + wh };
	else
		gather = { t0: t0, t1: t1, wh: wh };
	if (gather.t1 - gather.t0 < MIN_IV_MS)
		return;
	const g = gather;
	gather = null;
	const w = g.wh * 3600 * 1000 / (g.t1 - g.t0);
	power = w;
	level_feed(g.t0, g.t1, w);
}

/* --- the base load: 15 min means ------------------------------------ */

let bucket = null;	// { start, wh }
let today = null;	// { day, base, wh, fridge, fridge_ms, runs: [] }

function today_for(t)
{
	const d = day_of(t);
	if (!today || today.day != d) {
		if (today)
			day_done();
		today = { day: d, base: null, wh: 0, fridge: 0, fridge_ms: 0, runs: [] };
	}
	return today;
}

function bucket_add(t0, t1, wh)
{
	const start = Math.floor(t1 / BUCKET_MS) * BUCKET_MS;
	if (!bucket || bucket.start != start) {
		// a full 15 min only, not one with a gap (no impulse for long);
		// to the day it belongs to, before a new day starts
		if (bucket && bucket.full && today) {
			const w = bucket.wh * 3600 * 1000 / BUCKET_MS;
			if (today.base === null || w < today.base)
				today.base = Math.round(w);
		}
		bucket = { start: start, wh: 0, full: t0 <= start + 60000 };
	}
	bucket.wh += wh;
	today_for(t1).wh += wh;
}

function day_done()
{
	const td = today;
	ow.event("loads day=" + td.day + " base=" + (td.base === null ? "-" : td.base) + " wh=" + td.wh
		+ " fridge=" + td.fridge + " fridge_min=" + Math.round(td.fridge_ms / 60000));
}

/* --- steps ------------------------------------------------------------ */

let level = null;	// the steady power, W
let pending = null;	// { t, w } an interval off the level, waiting for a second

function tol(w)
{
	return Math.max(30, 0.12 * w);
}

function level_feed(t0, t1, w)
{
	if (level === null) {
		level = w;
		return;
	}
	if (Math.abs(w - level) <= tol(level)) {
		level = level * 0.7 + w * 0.3;
		pending = null;
		return;
	}
	if (pending && Math.abs(w - pending.w) <= tol(w)) {
		const now_w = (w + pending.w) / 2;
		step(pending.t, now_w - level);
		level = now_w;
		pending = null;
		return;
	}
	pending = { t: t0, w: w };
}

/* --- runs: a step up, later a matching step down --------------------- */

let open = [];		// { t, w } devices on
let heaters = [];	// heating phases not yet told: { start, end, w, wh, motors }

/* a device can draw no more than the level above the base: one that
   would is off already, its step down was missed (only for showing:
   a level switching on and off still gets its step down) */
function open_now()
{
	const room = level === null ? Infinity : level - base_w();
	return open.filter(o => o.w <= room * 1.25 + 60);
}

function step(t, dw)
{
	open = open.filter(o => t - o.t < OPEN_MAX_MS);
	if (dw > 0) {
		open.push({ t: t, w: dw });
		return;
	}
	const down = -dw;
	let best = -1, err = Infinity;
	for (let i = 0; i < open.length; i++) {
		const e = Math.abs(open[i].w - down);
		if (e <= Math.max(60, 0.25 * open[i].w) && e < err) {
			best = i;
			err = e;
		}
	}
	if (best < 0)
		return;
	const o = open.splice(best, 1)[0];
	run(o.t, t, (o.w + down) / 2, o.label);
}

function run(start, end, w, label)
{
	// named while it was on: learned and told by that name
	if (label) {
		learn(label, w, (end - start) / 60000);
		return tell(label, start, end, w, Math.round(w * (end - start) / 3600000));
	}
	// while an oven may be heating: its own switching, decided later
	if (oven && start >= oven.start - 60000) {
		if (oven.state == "on")
			return;
		oven.runs.push([ start, end, w ]);
		return;
	}
	run_now(start, end, w);
}

function run_now(start, end, w)
{
	const minutes = (end - start) / 60000;
	const wh = Math.round(w * (end - start) / 3600000);
	const td = today_for(end);
	const own = own_device(w, minutes);
	if (own)
		return tell(own, start, end, w, wh);
	if (fits("kettle", w, minutes))
		return tell("kettle", start, end, w, wh);
	if (fits("heater", w, minutes)) {
		heaters.push({ start: start, end: end, w: w, wh: wh, motors: 0 });
		return;
	}
	if (fits("fridge", w, minutes)) {
		td.fridge++;
		td.fridge_ms += end - start;
		return;
	}
	if (fits("motor", w, minutes))
		for (const h of heaters)
			if (start > h.end && start - h.end < 90 * 60000)
				h.motors++;
	if (w >= Number(opt("unknown_w", 500)) && minutes >= 1)
		tell("unknown", start, end, w, wh);
}

function tell(name, start, end, w, wh, extra)
{
	const minutes = Math.round((end - start) / 60000);
	ow.event("load name=" + name + " start=" + hhmm(start) + " minutes=" + minutes
		+ (w ? " w=" + Math.round(w) : "") + " wh=" + wh + (extra || ""));
	const td = today_for(end);
	td.runs.push({ name: name, start: start, minutes: minutes, wh: wh, w: w ? Math.round(w) : 0 });
	if (td.runs.length > 50)
		td.runs.shift();
}

/* the heating phases, once it is clear what they were */
function heaters_check(now)
{
	const gap = opt("dishwasher_gap", [15, 120]);
	const gmin = (Array.isArray(gap) ? Number(gap[0]) : 15) * 60000;
	const gmax = (Array.isArray(gap) ? Number(gap[1]) : 120) * 60000;
	// a heating phase held back by the oven check may be the next one
	if (oven && oven.state != "on")
		return;
	while (heaters.length) {
		const a = heaters[0];
		const b = heaters[1];
		if (b && b.start - a.end >= gmin && b.start - a.end <= gmax && quiet(a.end, b.start)) {
			heaters.splice(0, 2);
			tell("dishwasher", a.start, b.end, 0, energy_between(a.start, b.end) || a.wh + b.wh, " phases=2");
			continue;
		}
		// not decided before the time for a second phase is over
		if (!b && now - a.end < gmax)
			return;
		heaters.shift();
		if (a.motors >= 3)
			tell("washing", a.start, a.end + 60 * 60000, 0, a.wh, " motors=" + a.motors);
		else
			tell("heater", a.start, a.end, a.w, a.wh);
	}
}

/* between the dishwasher's heating phases only its pump runs: the mean
   above the base stays low (an oven switching on and off does not) */
function quiet(t0, t1)
{
	const wh = energy_between(t0, t1);
	if (wh === null || t1 - t0 < 60000)
		return true;
	return wh * 3600000 / (t1 - t0) - base_w() < 400;
}

function base_w()
{
	return today && typeof today.base == "number" ? today.base : 100;
}

/* --- the oven: heats up, then switches on and off -------------------- */

/* the power of each minute, from the impulses in it */
let minute = null;	// { m, wh }
let mins = [];		// [m, W] of the last minutes
let oven = null;	// { state: "hot" | "check" | "on", start, hot, since, last, runs: [] }

function oven_opt(k, def)
{
	const o = opt("oven", {});
	return o && typeof o == "object" && typeof o[k] == "number" ? o[k] : def;
}

function minute_add(t, wh)
{
	const m = Math.floor(t / 60000);
	if (minute && m > minute.m) {
		// the minutes between had no impulse
		for (let k = minute.m; k < m && k < minute.m + 30; k++)
			minute_done(k, k == minute.m ? minute.wh * 60 : 0);
		minute = null;
	}
	if (!minute)
		minute = { m: m, wh: 0 };
	minute.wh += wh;
}

function mean_since(m0)
{
	const a = mins.filter(x => x[0] >= m0);
	return a.length ? a.reduce((s, x) => s + x[1], 0) / a.length : 0;
}

function minute_done(m, w)
{
	mins.push([ m, w ]);
	while (mins.length > 30)
		mins.shift();
	const ex = w - base_w();
	const t = m * 60000;
	const pw = oven_opt("preheat_w", 1800), pmin = oven_opt("preheat_min", 6), cw = oven_opt("cycle_w", 400);
	if (!oven) {
		if (ex >= pw)
			oven = { state: "hot", start: t, hot: 1, since: m, last: t, runs: [] };
		return;
	}
	if (oven.state == "hot") {
		if (ex >= pw * 0.8) {
			oven.hot++;
			oven.last = t;
			return;
		}
		if (oven.hot < pmin)
			return oven_drop();
		oven.state = "check";
		oven.since = m;
		return;
	}
	const mean = mean_since(m - 9) - base_w();
	if (ex >= cw)
		oven.last = t;
	if (oven.state == "check") {
		// 10 min after heating up: still switching, an oven
		if (m - oven.since >= 9) {
			if (mean_since(oven.since) - base_w() < cw)
				return oven_drop();
			oven.state = "on";
			oven.runs = [];
			// its heating up is no heating phase of the dishwasher
			heaters = heaters.filter(h => h.start < oven.start - 60000);
			open = open.filter(o => o.t < oven.start - 60000);
		}
		return;
	}
	// on: over once little is drawn for 10 min, or after 5 h
	if ((m - oven.since >= 9 && mean < cw / 2) || t - oven.start > 5 * 3600000) {
		const end = oven.last + 60000;
		tell("oven", oven.start, end, 0, energy_between(oven.start, end) || 0);
		const s = oven.start;
		oven = null;
		open = open.filter(o => o.t < s - 60000);
	}
}

/* not an oven after all: what ran meanwhile counts as usual */
function oven_drop()
{
	const runs = oven.runs;
	oven = null;
	for (const r of runs)
		run_now(r[0], r[1], r[2]);
}

/* the meter's energy between two times, from the impulses kept */
let marks = [];		// [t, total], the last hours
function energy_between(t0, t1)
{
	let a = null, b = null;
	for (const m of marks) {
		if (m[0] <= t0)
			a = m[1];
		if (m[0] <= t1)
			b = m[1];
	}
	return a !== null && b !== null && b > a ? b - a : null;
}

/* --- kept over a reload ----------------------------------------------- */

let restored = false;
function restore()
{
	restored = true;
	const s = ow.config(STATE_KEY);
	if (s && typeof s == "object" && s.day && typeof s.wh == "number")
		today = { day: s.day, base: s.base === undefined ? null : s.base, wh: s.wh,
			fridge: s.fridge || 0, fridge_ms: s.fridge_ms || 0,
			runs: Array.isArray(s.runs) ? s.runs : [] };
	// heating phases waiting for a second one, e.g. the dishwasher's
	if (s && Array.isArray(s.heaters))
		heaters = s.heaters.filter(h => h && typeof h.start == "number" && typeof h.end == "number");
}

let saved_at = 0;
function save(now)
{
	if (!today || now - saved_at < 60000)
		return;
	saved_at = now;
	ow.config_set(STATE_KEY, Object.assign({}, today, { heaters: heaters }));
}

/* --- files --------------------------------------------------------- */

/* what runs now, as far as it can be told yet */
function running(now)
{
	const gap = opt("dishwasher_gap", [15, 120]);
	const gmax = (Array.isArray(gap) ? Number(gap[1]) : 120) * 60000;
	const hp = pattern("heater");
	let r = [];
	let phase = heaters.length ? heaters[heaters.length - 1] : null;
	if (phase) {
		// quiet up to now, or up to the next heating phase
		let t1 = now;
		for (const o of open)
			if (o.t > phase.end && o.t < t1 && o.w >= hp.min_w && o.w <= hp.max_w)
				t1 = o.t;
		if (now - phase.end > gmax || !quiet(phase.end, t1))
			phase = null;
	}
	if (oven && oven.state != "hot")
		r.push({ label: oven.state == "on" ? "oven" : "oven?", value: "since " + hhmm(oven.start) });
	for (const o of open_now()) {
		if (oven && oven.state != "hot" && o.t >= oven.start - 60000)
			continue;
		const min = Math.round((now - o.t) / 60000);
		// named while on, else a guess
		let what = o.label || null;
		if (!what && o.w >= hp.min_w && o.w <= hp.max_w)
			what = phase ? "dishwasher, 2nd heating" : min >= pattern("kettle").max_min ? "heating (dishwasher?)" : "heating";
		else if (!what)
			what = own_device(o.w, Math.max(min, 1));
		if (what || o.w >= Number(opt("unknown_w", 500)))
			r.push({ label: what || "on", value: Math.round(o.w) + " W since " + hhmm(o.t) });
	}
	if (phase && !r.some(x => x.label.startsWith("dishwasher")))
		r.push({ label: "dishwasher?", value: "heated " + hhmm(phase.start) + "-" + hhmm(phase.end)
			+ ", 2nd heating until " + hhmm(phase.end + gmax) });
	return r;
}

function status_text()
{
	let t = "power " + (power === null ? "-" : Math.round(power) + " W")
		+ (last_imp ? " (" + hhmm(last_imp) + ")" : "") + "\n";
	t += "level " + (level === null ? "-" : Math.round(level) + " W") + "\n";
	if (open.length)
		t += "on " + open.map(o => Math.round(o.w) + " W since " + hhmm(o.t)).join(", ") + "\n";
	for (const x of running(last_imp || Date.now()))
		t += "now " + x.label + ": " + x.value + "\n";
	if (heaters.length)
		t += "heating phases " + heaters.map(h => hhmm(h.start) + " " + Math.round(h.w) + " W").join(", ") + "\n";
	if (today) {
		t += "today " + today.day + ": " + today.wh + " Wh, base " + (today.base === null ? "-" : today.base + " W")
			+ ", fridge " + today.fridge + "x " + Math.round(today.fridge_ms / 60000) + " min\n";
		for (const r of today.runs)
			t += "  " + hhmm(r.start) + " " + r.name + " " + r.minutes + " min " + r.wh + " Wh\n";
	}
	return t;
}

function web_card()
{
	let rows = [];
	rows.push({ label: "Power", value: power === null ? "-" : Math.round(power) + " W" });
	for (const x of running(last_imp || Date.now()))
		rows.push({ label: "▶ " + x.label, value: x.value });
	if (today) {
		rows.push({ label: "Today", value: (today.wh / 1000).toFixed(1) + " kWh, base "
			+ (today.base === null ? "-" : today.base + " W") });
		rows.push({ label: "Fridge", value: today.fridge + " runs, " + Math.round(today.fridge_ms / 60000) + " min" });
		for (const r of today.runs.slice(-6))
			rows.push({ label: r.name, value: hhmm(r.start) + ", " + r.minutes + " min, " + r.wh + " Wh" });
	}
	return JSON.stringify([ { title: "Power", order: 30, rows: rows } ]) + "\n";
}

/* "hairdryer" names the last unknown run, "hairdryer 07:12" the run
   started then (also one taken for another device): its power and
   length are learned as that device, or widen what was learned */
function label(text)
{
	// "-name" forgets an own device
	const f = /^-([\wäöüß-]{1,24})$/i.exec(String(text).trim());
	if (f) {
		const name = f[1].toLowerCase();
		const d = opt("devices", {});
		if (!d || typeof d != "object" || !(name in d))
			return false;
		const n = JSON.parse(JSON.stringify(d));
		delete n[name];
		ow.config_set("devices", n);
		ow.event("load forget=" + name);
		return true;
	}
	const m = /^([\wäöüß-]{1,24})(?:\s+(\d{1,2}):(\d{2}))?$/i.exec(String(text).trim());
	if (!m)
		return label_err("not \"name\" or \"name HH:MM\"");
	if (!today)
		return label_err("no runs today yet");
	const name = m[1].toLowerCase();
	if (name == "unknown")
		return label_err("\"unknown\" is no name");
	// with a time: the run that started closest to it, within 5 min
	const at = m[2] === undefined ? null : Number(m[2]) * 60 + Number(m[3]);
	let r = null, best = Infinity;
	for (let i = today.runs.length - 1; i >= 0; i--) {
		const x = today.runs[i];
		const d = new Date(x.start);
		const diff = at === null ? (x.name == "unknown" ? 0 : Infinity)
			: Math.abs(d.getHours() * 60 + d.getMinutes() - at);
		if (diff <= 5 && diff < best) {
			r = x;
			best = diff;
			if (at === null)
				break;
		}
	}
	if (!r) {
		// a device still on: named once it is off, learned then
		let on = null, err = Infinity;
		for (const o of open_now()) {
			const d = new Date(o.t);
			const diff = at === null ? 0 : Math.abs(d.getHours() * 60 + d.getMinutes() - at);
			if (diff <= 5 && (at === null ? !on || o.t > on.t : diff < err)) {
				on = o;
				err = diff;
			}
		}
		if (on) {
			on.label = name;
			label_error = "";
			ow.event("load label=" + name + " start=" + hhmm(on.t) + " w=" + Math.round(on.w) + " running=1");
			return true;
		}
		return label_err(at === null ? "no unknown run today, nothing on now" : "no run started within 5 min of "
			+ m[2].padStart(2, "0") + ":" + m[3] + ", nor anything on since then");
	}
	label_error = "";
	// a run of its own power: learned; one switching on and off (the
	// oven, the dishwasher) only gets the name
	const w = r.w || 0;
	if (!(w > 0) || !r.minutes) {
		const was = r.name;
		r.name = name;
		ow.event("load label=" + name + " start=" + hhmm(r.start) + " minutes=" + r.minutes + " was=" + was);
		return true;
	}
	learn(name, w, r.minutes);
	const was = r.name;
	r.name = name;
	ow.event("load label=" + name + " start=" + hhmm(r.start) + " minutes=" + r.minutes
		+ " w=" + Math.round(w) + " was=" + was);
	return true;
}

/* a run of name with that power and length: an own device, or one
   learned before widened */
function learn(name, w, minutes)
{
	let d = opt("devices", {});
	d = d && typeof d == "object" ? JSON.parse(JSON.stringify(d)) : {};
	const lo = { min_w: Math.round(w * 0.85), max_w: Math.round(w * 1.15),
		min_min: Math.max(0.5, Math.floor(minutes * 0.5)), max_min: Math.ceil(minutes * 2 + 2) };
	const o = d[name];
	if (o && typeof o == "object" && typeof o.min_w == "number" && typeof o.max_w == "number") {
		o.min_w = Math.min(o.min_w, lo.min_w);
		o.max_w = Math.max(o.max_w, lo.max_w);
		o.min_min = Math.min(typeof o.min_min == "number" ? o.min_min : lo.min_min, lo.min_min);
		o.max_min = Math.max(typeof o.max_min == "number" ? o.max_min : lo.max_min, lo.max_min);
		o.n = (o.n || 1) + 1;
	} else
		d[name] = Object.assign(lo, { n: 1 });
	ow.config_set("devices", d);
}

let label_error = "";
function label_err(why)
{
	label_error = why;
	return false;
}

function label_text()
{
	let t = label_error ? "last label failed: " + label_error + "\n" : "";
	const d = opt("devices", {});
	if (d && typeof d == "object")
		for (const name in d) {
			const p = d[name] || {};
			t += name + ": " + p.min_w + "-" + p.max_w + " W, " + p.min_min + "-" + p.max_min + " min"
				+ (p.n ? ", " + p.n + "x labelled" : "") + "\n";
		}
	if (today)
		for (let i = today.runs.length - 1; i >= 0; i--)
			if (today.runs[i].name == "unknown") {
				const r = today.runs[i];
				t += "last unknown: " + hhmm(r.start) + " " + r.minutes + " min " + (r.w || "-") + " W\n";
				break;
			}
	return t || "no own devices\n";
}

function onWrite(path, data)
{
	if (path == LABEL_FILE)
		return label(data);
	return false;
}

function onRead(path)
{
	if (path == LABEL_FILE)
		return label_text();
	if (path == STATUS_FILE)
		return status_text();
	if (path == WEB_FILE)
		return web_card();
	return null;
}

/* --- actions ---------------------------------------------------------- */

const MARKS_MS = 4 * 3600 * 1000;

function onAction(code, val, data)
{
	switch (code) {
	case ACT_INITIALIZED:
		ow.file_add(STATUS_FILE, 4096);
		ow.file_add(WEB_FILE, 4096);
		ow.file_add(LABEL_FILE, 1024);
		break;
	case ACT_PERIODIC_SECOND:
		if (!restored)
			restore();
		break;
	case ACT_EVENT: {
		if (!data || data.kind != "meter" || typeof data.ts != "number")
			break;
		if (!restored)
			restore();
		const m = /\btotal=(\d+)/.exec(data.line);
		if (!m)
			break;
		const total = Number(m[1]);
		impulse(data.ts, total);
		marks.push([ data.ts, total ]);
		while (marks.length && data.ts - marks[0][0] > MARKS_MS)
			marks.shift();
		heaters_check(data.ts);
		save(data.ts);
		break;
	}
	}
	return 0;
}
