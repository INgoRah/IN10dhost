# Plugins

The daemon loads plugins as shared objects at runtime and forwards
events to them. There are two ways to write one: a C++ plugin
implementing the `Plugin` interface, or a JavaScript file run by the
bundled `jsengine` plugin.

## Managing plugins through the filesystem

Every loaded plugin is a directory under `settings/plugins`. In it, the
`config` file is the plugin's config as JSON, and each setting of that
config is a file of its own:

```sh
ls  /mnt/1wire/settings/plugins                 # what is loaded
ls  /mnt/1wire/settings/plugins/telegram        # config token chat_id ...
cat /mnt/1wire/settings/plugins/telegram/config # all of it, as JSON
cat /mnt/1wire/settings/plugins/telegram/min_interval_ms
echo 2000 > /mnt/1wire/settings/plugins/telegram/min_interval_ms
```

A write goes to the plugin's `config_set()` at once. A setting that is
text stays text (a chat id `21941470` is not turned into a number), any
other is read as JSON (`42`, `true`, `[1,2]`). A setting a plugin does
not have is refused. Like everything else it is only kept on restart
once the config is saved, see `settings/save`.

Loading and unloading:

```sh
mkdir /mnt/1wire/settings/plugins/example       # load libexample.so
touch /mnt/1wire/settings/plugins/example       # same; loaded already -> reload
rmdir /mnt/1wire/settings/plugins/example       # unload (rm -r)
echo reload > /mnt/1wire/settings/plugins/example/config   # reload all plugins
echo rm      > /mnt/1wire/settings/plugins/example/config  # same as rmdir
```

A JSON object written to `config` replaces the plugin's whole config,
as if it came from `data.json`, e.g. every script of the jsengine at
once:

```sh
echo '{"scripts": ["/opt/lib/in10dfs/astro.js", "/opt/lib/in10dfs/weather.js"]}' \
    > /mnt/1wire/settings/plugins/jsengine/config
```

`touch` on a name that is not loaded yet loads it; on one that already
exists it reloads. Reloading only does real work when something
changed: the loader keeps a content hash of each `.so`, so a redeploy
that produced identical bytes is a no-op, and a plugin whose library is
unchanged just gets its config handed back, so a plugin can re-read
external files. A reloaded plugin keeps its config across the swap.
Touching one of its settings reloads nothing.

`jsengine` does not need this for its scripts: it notices an edited
script by itself, see below. Its scripts are directories of their own,
see [script options](#script-options), and can be added and stopped
while it runs:

```sh
echo /opt/lib/in10dfs/weather.js > /mnt/1wire/settings/plugins/jsengine/add
rmdir /mnt/1wire/settings/plugins/jsengine/weather     # stop it again
```

An added script starts at once, at the end of the list, and gets
`ACT_INITIALIZED` and `ACT_READY` like one that was reloaded. The path
has to be absolute; a script that is in the list already is refused
(`File exists`). Its options are set afterwards below
`jsengine/<name>/options/`. Both change the config, which is kept
once it is saved (`settings/save`).

Plugins listed in the config file (`data.json`) are loaded at startup:

```json
"plugins": {
    "example":  { "enabled": true },
    "jsengine": { "script": "/opt/lib/in10dfs/example.js" }
}
```

The key is the plugin name; the daemon loads `lib<name>.so`, looking
first next to the executable and then in `/opt/lib/in10dfs`. The value
is handed to the plugin's `config_set()` and comes back out of
`config_get()` when the config is saved.

A C++ plugin whose config is not a flat object can give the file system
a view of it with `options_get()` and take writes in `option_set()`
(see plugin.h); the defaults show `config_get()` and write through
`config_set()`.

## Writing a JavaScript plugin

Point `jsengine` at a `.js` file and define a global `onAction`. See
[example.js](example.js) for a working one.

```js
function onAction(code, val, data)
{
    if (code == 7 && data)            /* ACT_ALARM_AFTER */
        ow.log("alarm on bus " + val + " from " + data.rom);
    return 1;                         /* 1 = handled, 0 = ignored */
}
```

Several scripts can run side by side, listed in the config:

```json
"jsengine": { "scripts": [ "/opt/lib/in10dfs/brightness.js",
                           "/opt/lib/in10dfs/vacation.js" ] }
```

`"script": "<file>"` still works for a single one. Every script runs in
a context of its own, so they do not see each other's globals: each can
have its own `onAction`, `onRead` and `onWrite` and variables of the
same name. Every event goes to all of them in the order of the list,
and what they return is added up. A script that fails to load or
throws leaves the others running, and a file one of them added cannot
be added by another.

Available to scripts:

| call | does |
| --- | --- |
| `ow.config(key[, default])` | a setting of this script, see [script options](#script-options); without arguments all of them as an object |
| `ow.log(msg)` | write to the daemon log |
| `ow.event(msg)` | write an event line, `"<kind> key=value ..."`, e.g. `ow.event("presence count=2")` - see [events](../ReadMe.md#events) |
| `ow.pio_set(rom, byte)` | write all ds2408 PIOs at once (raw output latch byte) |
| `ow.pin_switch(rom, pin, state[, level])` | switch one ds2408 pin; `state` is `ow.ON`, `ow.OFF` or `ow.TOGGLE`, `level` is used by a PWM pin |
| `ow.level_set(rom, pin, level)` | set a ds2408 PWM pin to `level` 0..255, 0 is off |
| `ow.brightness_set(rom, value)` | hand a ds2408 the current brightness 0..255, for devices without their own light sensor |
| `ow.threshold_set(rom, value)` | brightness 0..255 above which a ds2408's timed lights switch |
| `ow.extport_set(rom, ddr, port)` | set a ds2408's extended port (experimental, owSlave PORTC/DDRC; PC0..PC5) |
| `ow.notify(text)` | short for `ow.file_write("telegram/send", text)`: queue a message for the [telegram](#telegram) plugin, `false` if it is not loaded or not set up; returns at once, the sending happens in a thread of its own |
| `ow.notify_photo(url[, caption])` | short for `ow.file_write("telegram/photo", url + "\n" + caption)`: the telegram plugin downloads the picture at `url` (e.g. a camera snapshot) and sends it with the optional caption; if the download fails the caption goes out as text. `false` if telegram is not loaded or set up |
| `ow.sleep(ms)` | wait 0..100 ms, e.g. for a pulse between two calls; counts towards the 200 ms limit |
| `ow.temp(rom)` | read a ds1820 temperature, `null` if that rom is not one |
| `ow.temps()` | every temperature sensor as last read, without bus access: `[{rom, name, room, temp, hum, stale, window}, ...]`; `temp` `null` without a good reading, `hum` `null` for a sensor without humidity, `window` true while it sees an open window |
| `ow.volt(rom, channel)` | read a cached ds2450 voltage |
| `ow.pins([role])` | the pins with that role (`"light"`, ...), or with any role, as `[{rom, pin, name, role, room, output, on}, ...]` |
| `ow.role_switch(role, on)` | switch every output with that role on (`true`/`ow.ON`) or off, true when all of them switched |
| `ow.dark_set(dark[, room])` | set the astro flag of the switches: `true` from sunset to sunrise, see `/switches/dark`; with a room (e.g. `"kitchen"`, case does not matter) that room's own flag, see `/rooms/<room>/dark` |
| `ow.dark_clear(room)` | the room follows the astro flag again |
| `ow.is_dark([room])` | the flag in effect: the astro flag, or for a room its own while it has one |
| `ow.file_add(path, size)` | add a file to the file system, e.g. `"status/my_stuff"`, true when it could be added (see [Files](#files)) |
| `ow.file_remove(path)` | remove one of the script's files again |
| `ow.file_read(path)` | read a file of any plugin or script as a string, e.g. `"fritzbox/home"`; `null` when it fails. A file of the calling script itself gives `null` (it is running already) |
| `ow.file_write(path, data)` | write `data` as text to a file of any plugin or script, e.g. `ow.file_write("alexa/announce", "Post ist da")`; `true` when it was taken. Another script's file runs its `onWrite()`; a file of the calling script itself gives `false` |
| `ow.config_set(key, value)` | set one of the script's [options](#script-options) to any JSON value, `undefined` removes it; saved with the config when in10dfs stops |
| `ow.http_post(url, body, opts, cb)` | the same as a POST of `body`; `opts` (or `null`): `headers` as `["Name: value", ...]`, `user` and `password` for basic or digest authentication, whichever the server asks for. Redirects are not followed |
| `ow.probe(ip, ports, cb)` | is an IPv4 address there: an ICMP echo and a TCP connect to each of `ports` (at most 4; `null`: 62078, which an iPhone answers asleep too), in the background; a reply or a refused connection counts. `cb(1, "icmp"\|"tcp")` or `cb(0, "")` within 1.5 s. Needs no libcurl; ICMP needs root or `net.ipv4.ping_group_range` |
| `ow.http_get(url, cb)` | fetch an `http://` or `https://` URL in the background; `cb(status, body)` gets the HTTP status and the answer (at most 512 KB), or `0` and the error text when it failed (15 s timeout). The callback comes with one of the next events, within about a second of the answer, with 1 s to run, for parsing a large answer. `true` when queued, `false` with 8 requests pending already or without libcurl at build time. A reload of the script drops its pending callbacks |

An unknown role throws a `RangeError`. For an input `on` is its sensed
level, for an output whether it is on.

Reading one of the script's files calls `onRead(path)`; what it returns
is the content, a number reads as its digits, `null` or `undefined`
makes the file unreadable. Writing calls `onWrite(path, data)` with the
written text, returning `false` refuses it. Without `onWrite` the files
are read only. A reload of the script drops its files, the new version
adds its own, typically from its top level:

```js
let target = "21";
ow.file_add("heating/target", 8);

function onRead(path)        { return target; }
function onWrite(path, data) { target = data.trim(); }
```

A ds2408's `ACT_ALARM_AFTER` payload carries, besides `bus` and `rom`,
`latch` (the latches of this alarm, one bit per PIO) and `sensed` (the
levels read with them), so a script can react to one input:

```js
case ACT_ALARM_AFTER:
    if (data.latch & (1 << 5) && data.sensed & (1 << 5))
        ow.log(data.rom + ": PIO 5 changed, now high");
    return 1;
```

A ds2408's `ACT_DEV_CHANGE` payload carries, besides the raw `pio`
byte, a `changed` list with the outputs that changed: `{pin, on, name,
role, room}`. That is enough to notice a light coming on while nobody
is home:

```js
case ACT_DEV_CHANGE:
    if (data && data.changed)
        for (const c of data.changed)
            if (c.role == "light" && c.on && away)
                ow.log(c.room + " " + c.name + " switched on");
    return 1;
```

The ds2408 calls return true on success and false when `rom` is not a
ds2408 or the bus transfer failed. A `pin` outside 0..7 or a value
outside 0..255 throws a `RangeError`.

`rom` is always the dotted string form, `"29.0200FDFF6677F8"`, the same
form the event payloads carry. It is a string rather than a number
because a 64 bit rom code does not survive a JavaScript double intact.

Saving a script is enough to change it, no `touch` or reload needed.
Every event first checks the file's modification time, and on a change
its contents, and loads it again when they differ. The once-a-second
`ACT_PERIODIC_SECOND` event means an edit is live within about a
second. Like any load this starts that script from a clean global
object, so values kept in global variables start over. A script with a
syntax error is logged and stays inactive until it is fixed and saved
again. The other scripts keep running untouched.

Two limits worth knowing. A callback is interrupted after 200 ms (an http callback after 1 s), so a
runaway loop cannot hang the daemon. And events that arrive *while* a
callback is running are dropped rather than nested — otherwise a script
that sets a PIO from its `ACT_DEV_CHANGE` handler would trigger itself
forever.

### Scripts that come with in10dfs

- [example.js](example.js): the events and calls, to start from
- [astro.js](astro.js): sunrise and sunset for a place (latitude and
  longitude at the top of the script), sets `/switches/dark` from them,
  optionally per room with times of their own; `status/astro` shows
  today's times. Calculated, no network needed.
- [scary-door.js](scary-door.js): a pulse on an owSlave's extended port
  when a door contact opens
- [weather.js](weather.js): today's minimum and maximum, the
  temperature now, rain and sunshine from Open-Meteo (free, no key) in
  `weather/tmin`, `tmax`, `temp`, `rain`, `rain_prob`, `sun`, `clouds`
  and `status/weather`, and the next 48 hours (temperature, sun in
  W/m²) as JSON in `weather/hourly` for heating.js. Fetched at fixed times (`times`, default
  04:30 07:00 10:00 13:00 16:00 19:00; 04:30 always) and once at the
  start, a failed fetch again every 10 minutes; with `iobroker` set also pushed there
  through simple-api. Logs an event line per reading. Options in the
  script's header, needs `ow.http_get()`
- [fritzbox.js](fritzbox.js): a FRITZ!Box over TR-064, polled every
  `interval` minutes (default 5): the internet traffic in total
  (`fritzbox/rx_bytes`, `tx_bytes`), since the poll before and over the
  last 15 minutes in kbit/s (`rx_rate`, `tx_rate`, `rx_avg15`,
  `tx_avg15`), and the `devices` to watch, by IP address or name:
  `fritzbox/devices/<entry>/active`, `seen`, `via`, `ip`, `name`, `mac`,
  an event when one comes or goes. Presence: a device is there while
  the box lists it active or it answers a probe from the board
  (`ow.probe()`, every `probe_interval` seconds, 60) - also behind
  another router or mesh - and away only after `hold` minutes (15)
  without either, for iPhones that drop off the WLAN while asleep.
  A device that answers a ping while it is on (a TV, a PC) can have a
  shorter hold of its own, `holds` (`{"TELEFUNKEN-TV": 2}`): it is away
  that many minutes plus at most one `probe_interval` after it went
  off, and a failed probe then counts more than the box, which lists a
  device that is off as active for minutes;
  `fritzbox/devices/present` lists the ones present; with `users`
  (`{"anna": ["phone-anna", "watch-anna"], ...}`, their devices watched
  too) `fritzbox/users/<user>/present` and `since`, `fritzbox/users/home`
  who is in, and `fritzbox/home` 1 while anyone is at home, 0 when all
  are away (events `fritzbox user=anna home=1`, `fritzbox home=0`); `fritzbox/devices/list` has every device online,
  watched or not, as `<ip> <mac> <name>` lines. `fritzbox/wlan` is 1
  while the WLAN is on; writing 0 or 1 switches 2.4 and 5 GHz together
  (option `wlan`, `[1, 2]`), the guest network stays as it is. The
bands are switched one after the other, and a band that didn't follow
is asked up to two more times; the event names each band
(`fritzbox wlan=1 bands=1:1,2:1 reason=motion`). The web switch only
shows on with all bands on, otherwise which one is off. By
  itself: a light switched (watched by its state, so also one the
  owSlave switches itself or a PWM one), a motion detector or a button
  (pin roles light, motion, button) switches it on, also when only one
band is off - the box is asked
  first, its WLAN may have gone off since the last poll - and counts as
  someone at home;
  it goes off after `wlan_off_away` minutes (30) with nobody at home
  (with `users` only), and at `night` ("23:00-06:00") when `rx_avg15`
  is below `wlan_off_night` kbit/s (2000) and nothing moved for
  `wlan_quiet` minutes (30) - never sooner than that after it came on.
  While it is off the hold time stands still, so phones that drop off
  with it do not make anyone leave. Wake on LAN: the watched devices in
  `wake` (`["MyCloudEX2Ultra"]`, the MAC from the box's host list, or
  `{"nas": "00:11:22:33:44:55"}` with one given) get a file
  `fritzbox/devices/<entry>/wake`; writing 1 has the box wake it
  (`X_AVM-DE_WakeOnLANByMACAddress`, event `fritzbox device=<entry>
  wake=1`), reading it gives "wake sent HH:MM", an error or
  "awake"/"asleep", and its row on the Devices card gets a switch that
  wakes it. Any TR-064 action can be tried by writing it as
  JSON to `fritzbox/call` and reading the answer from there.
  `status/fritzbox` shows it all. Needs a box user (`user`,
  `password`), "access for applications" on, FRITZ!OS 7.10 or later for
  the devices, and `ow.http_post()`. The traffic comes from the box's
  UPnP status (64 bit counters, "transmit status information over
  UPnP"), without it from TR-064's 32 bit counters
- [presence.js](presence.js): an output (`rom`, `pin`, by default
  29.0200FDFF6677F8 pin 2, e.g. the hot water circulation) on for
  `duration` minutes (3) at the `times` of the day (`["06:00",
  "12:00", "18:00"]`), each once a day, when someone is at home by
  `fritzbox/home` (option `home_file`; without the file as if someone
  were). The first time is the morning: it starts with the first light
  switched, motion or button (pin roles) after it and before the next
  time, or not at all that day. `presence/vacation` 1 stops all of it;
  written by hand or the web card's switch, kept in the script's options
  and readable by other scripts with `ow.file_read("presence/vacation")`.
  Writing 1 to `presence/run` runs it now, 0 stops it. `status/presence`
  and the web card show the next run, the last and what was skipped
  (events `presence run=...`, `presence skip=<time> reason=...`)

- [loads.js](loads.js): which devices draw power, from the house meter's
  impulses alone (the `meter` data points, see `ACT_EVENT`). The time
  between two impulses (2 Wh each) is the power; steps up and matching
  steps down are runs of one device, told by power and length: the
  kettle (1.5-3.2 kW, 1-7 min), the dishwasher (two heating phases of
  1.5-3.5 kW, 7-40 min each, 15-120 min apart), the washing machine (one
  heating phase with short motor runs after it), any other heating
  phase as `heater`, anything else from `unknown_w` (500 W) up as
  `unknown`. The oven heats up (about 1.8 kW above the base for 6 min
  or more) and then switches on and off (option `oven`); its switching
  is not taken for kettles or a dishwasher, whose two heating phases
  need a quiet time between them. A run can be named: writing `hairdryer` to `loads/label`
  names the last unknown run, `hairdryer 07:12` the run started closest
  to then (within 5 min; reading `loads/label` tells why a name failed),
  or a device still on, which is told and learned by that name once off;
  its power and length are kept as an own device (option `devices`,
  checked first) and told by that name from then on; `-hairdryer`
  forgets it. The card and `status/loads` also show what runs now,
  e.g. the dishwasher between its two heating phases. The fridge
  (40-150 W, 4-45 min) is counted, not told each
  time; the base load is the lowest 15 min mean of the day. Events
  `load name=kettle start=07:02 minutes=3 w=2050 wh=102`, at midnight
  `loads day=... base=85 wh=4612 fridge=31 fridge_min=420`; files
  `status/loads` and `web/loads` (a card on the Devices tab). The
  limits per device can be changed with `patterns`, e.g.
  `{"kettle": {"min_w": 1800}}`. Devices switching in the same minute
  blur into one step, and the fridge only shows while little else
  changes, mostly at night.
- [heating.js](heating.js): the heating per room, offline. Each room
  has a sensor, its relays and a profile of temperatures for workdays
  and for weekends (public holidays of `holiday_state` and `days_off`
  count as weekend days): `{"05:00": 21, "08:00": 20, "22:30": 18}`,
  each from its time on, before the first one the last of the day
  before. On below target - `hysteresis` (0.2 K), off at target +
  it, each state kept `min_switch` minutes (5) at least, on at most
  `max_on` minutes (240) in a row, then a `pause` (20). A warmer zone
  starts `preheat` minutes (30) early. Less: `away_decrease` (2 K)
  while `fritzbox/home` is 0 for `away_after` minutes (30), but only
  within `presence_day` (08:00-22:00) - at night everybody sleeps, and
  the morning warms up as the profile says; `vacation_decrease` (4 K)
  while `heating/vacation` (or `presence/vacation`) is 1;
  `absent_decrease` (3 K) for a room not in use, all day, while
  `heating/<room>/absent` is set: write `1` (until `0`), minutes
  (`120`) or a time (`17:30`, the next one), kept over a restart (with
  vacation or away the larger decrease counts, a boost still heats);
  never below `frost` (12 °C). An open window switches the room off: the
  sensor's detection, and the room's `windows` - contacts
  `{"rom": "29.0B01F4FE66779B", "pin": 5, "open": 1, "delay": 60}`
  (open at that input level for `delay` seconds, so walking through a
  door does not count; the pin needs a role) or more sensors by ROM;
  event `heating room=... window=1 by=<names>`. `heating/<room>/boost`: write `60` or `90 3` for that
  many minutes and K more (`boost` option: 2 K, 60 min for a `1`):
  more than the target, or than the room's temperature when the boost
  began if that is higher (an evening, the target far below),
  `0` ends it. A relay with a `factor` (e.g. 0.8
  for a second radiator of the room) is on that part of each `cycle`
  (10 min) while the room heats. `mode`: `shadow` (default) decides
  and logs but switches nothing, to run next to another control until
  trusted; `on` switches; `off` keeps all off; `heating/mode` changes
  it, kept in the options. Files `heating/<room>/target`,
  `status/heating`, `heating/state` (JSON for the web page's Heating
  tab, see [Heating tab](#heating-tab)); events
  `heating room=... on=1 temp=... target=... why=...` and `heating
  room=... target=... why=...` (why: profile, preheat, boost, away,
  absent, vacation, frost, window, recover, max_on, sensor, mode, summer,
  solar).

  After a window or door was open, `recover` (min, default 30) keeps
  the heating off for twice as long as it was open, at most that long:
  the warm floor and walls bring the room back by themselves, and heat
  started now would arrive when the room is warm again. Not when the
  room is more than 1 K below the target, nor during a boost; event
  `heating room=... recover=<minutes>`, 0 turns it off.

  With weather.js (`weather/hourly`), the forecast steers it as well -
  for an underfloor heating that reacts in hours, not minutes:
  `season` `{"off": 15, "on": 13}` stops heating (frost guard and
  boost still work) while the mean of the next 24 hours is above
  `off`, until it is below `on`, decided at the start and at 05:00;
  `preheat_outside` `{"base": 60, "per_k": 5, "ref": 10, "min": 60,
  "max": 180}` starts a warmer zone `base + per_k * (ref - the coldest
  hour until then)` minutes early instead of `preheat`; `early_off`
  (K) heats only to that much below the target, the floor brings the
  rest; `solar` `{"less": 0.5, "full": 300, "hours": 4}` (per room, for
  one the sun warms) lowers the target by up to `less` K while the mean
  sun of the next `hours` hours is high, all of it from `full` W/m² on,
  in steps of 0.1 K (why `solar`; not during a boost). Without a
  forecast it keeps the fixed rules.

  A deploy (the script reloads) or a restart keeps today's minutes on,
  a running boost and the trend's readings: heating.js writes them
  each minute to its option `_state`, saved with the config. Options
  starting with `_` are a script's own state; the Settings tab does not
  show them.

  Learning data, from a room's first relay as it really is (in shadow
  mode too, when another control drives it): `heating room=...
  phase=on temp= target= outside=`, `phase=off minutes= temp= rise=
  reached= outside=` and, when the room cools again after its peak,
  `overshoot= peak= after= outside=`. The options are at
  the top of the script; every one but `rooms` and `mode` can be set
  per room as well

Running scripts needs `libqjs0` installed on the target (it is in
`trixie-backports` for Debian 13). Without quickjs at build time the
`jsengine` plugin is simply not built and everything else still works.

## Writing a C++ plugin

Drop a `.cpp` into this directory: the build turns every file here into
its own `lib<file>.so`. Start from [example.cpp](example.cpp).

Implement `Plugin` (see [../include/plugin.h](../include/plugin.h)) and
export the two factory functions:

```cpp
extern "C" Plugin* create_plugin()        { return new MyPlugin(); }
extern "C" void destroy_plugin(Plugin* p) { delete p; }
```

The interface is:

| method | when |
| --- | --- |
| `init(logger, devices)` | right after loading |
| `action(ev)` | on every event, see below |
| `config_get()` / `config_set(j)` | config save/load, and on reload |
| `info()` | print a version banner |
| `exit()` | before unloading |
| `fs_read(path, buf, size)` / `fs_write(path, buf, size)` | a read or write of one of its files, see below |
| `options_schema()` | its settings with defaults and docs, as a script's [`OPTIONS`](#declaring-the-options): files for the ones not set, the Settings tab of the web page; optional |

`action()` receives an `ActionEvent`:

```cpp
struct ActionEvent {
    int         code;   /* ACT_* */
    int         val;    /* bus number for the alarm actions, else 0 */
    const json* data;   /* payload, or nullptr */
};
```

`data` is owned by the daemon and only valid for the duration of the
call — copy anything that has to outlive it.

### Files

A plugin can add files of its own to the file system, usually in
`init()`, through `files` (set before `init()` runs):

```cpp
files->file_add(this, "status/my_stuff", 32);   // /status/my_stuff
files->file_add(this, "heating/target", 8);     // /heating/target
files->file_remove(this, "heating/target");
```

The path is relative to the root, `/` separates directories. The
directories are made up from the paths; only reads and writes of the
files reach the plugin, in `fs_read()` and `fs_write()` with the path
as it was added. The size is what the file is listed with and the most
one read returns (the first read returns all of it); adding the same
path again changes it. Without its own `fs_write()` a file is read
only.

The root, `settings/` and `status/` can hold plugin files next to the
daemon's own, but none of the daemon's files can be taken, nor
`settings/plugins/`. `switches/`, `role/`, `alarm/`, `bus.<n>/` and the
devices belong to the daemon alone. A path taken already, by the daemon
or another plugin, as a file or as a directory, makes `file_add()`
return false. When a plugin is unloaded or reloaded its files go with
it. See [example.cpp](example.cpp), which adds `status/example` and
`example/echo`.

### Events

| code | value | when | `val` / `data` |
| --- | --- | --- | --- |
| `ACT_INITIALIZED` | 2 | after config load | |
| `ACT_READY` | 3 | devices are up and usable | |
| `ACT_PERIODIC_SECOND` | 4 | once a second | |
| `ACT_ALARM_AFTER` | 7 | alarm, after default handling | `val` = bus, `data` = `{bus, rom}` |
| `ACT_DEV_CHANGE` | 8 | a device changed state | `data` = `{bus, rom, pio}` |
| `ACT_DEV_WATCHDOG` | 9 | a ds2408 was reset by its watchdog, its cached outputs, levels, threshold and brightness are already restored | `val` = bus, `data` = `{bus, type, rom, status, brightness, threshold}`, `status` 0x88 for a watchdog, 0x80 for power-on or brown-out |
| `ACT_DEV_WARN` | 10 | a device had a problem: a bad CRC. Raised next to the log line, after the device is unlocked | `val` = bus, `data` = `{bus, type, rom, kind, msg}`; `kind` is `"crc"` (reading dropped or retried) or `"crc_failed"` (a ds2408 register read failed its CRC on every retry, its cached state is stale) |
| `ACT_EVENT` | 11 | an event line (`temp dev=Büro val=20.5`, `fritzbox wlan=0 ...`, also those of scripts) or a data point that isn't logged (`meter dev=control w=230 total=...` at each meter impulse); handed on in order with the next second, also when the log level hides events | `data` = `{line, kind, ts, logged}`, `ts` in ms since 1970 when it happened, `logged` false for a point |

A plugin loaded after the start (`touch settings/plugins/<name>`, a
reload) gets `ACT_INITIALIZED` and `ACT_READY` as far as they were sent
already, on its own, right after its config is applied. The same goes
for a script the engine reloads because it was edited. So setting up in
`onAction` for those events (adding files, ...) works however late a
plugin or script starts.

`ACT_CFG_LOAD` (0), `ACT_CFG_SAVE` (1) and `ACT_ALARM_BEFORE` (6) are
declared in `plugin.h` but nothing dispatches them yet, so a handler
for one of those will never be called.

Return `1` from `action()` when the event was handled and `0` when it
was not. The alarm actions read more into it — see the comment on
`Plugin::action()` in `plugin.h`.

Reaching a device means looking it up and casting to the interface for
its type:

```cpp
IDev* dev = devices->get_dev(0x290200FDFF6677F8);
IDS2408* d = dynamic_cast<IDS2408*>(dev);   /* nullptr if not a ds2408 */
if (d)
    d->pio_set(1);
```

`IDS2408`, `IDS1820` and `IDS2450` are separate base classes, not
derived from `IDev`, so `dynamic_cast` sidecasts between them.

### Things to be careful about

`action()` is called from the background poll worker, from the FUSE
threads and from device code, so a plugin holding state needs its own
locking. A plugin that starts threads has to stop them in `exit()` —
the library is unloaded right after, and any thread still running in it
takes the daemon down with it.

An exception thrown out of `action()` is caught and logged, and the
other plugins still run. That containment is not airtight though: the
daemon links `-static-libstdc++`, so an exception crossing the plugin
boundary can fail to unwind and abort instead. Don't rely on throwing
across it.

## Building by hand

The CMake build does this for you; this is the equivalent single
command:

```sh
g++ -std=c++20 -fPIC -I ./include/ -I /usr/include/ -shared \
    plugin/basic.cpp -o build-native/bin/libbasic.so
```

## telegram

Sends messages to a Telegram bot chat (libcurl). Create a bot with
@BotFather, send it a message and read your `chat_id` from
`https://api.telegram.org/bot<token>/getUpdates`.

```json
"plugins": {
    "telegram": { "token": "123456:ABC...", "chat_id": "-100123456" }
}
```

Optional: `min_interval_ms` (default 1100, Telegram allows about one
message a second per chat) and `max_queue` (default 20, the oldest
message is dropped when more are waiting).

Anything written to `telegram/send` is queued and sent by a worker
thread, so a slow or unreachable network never delays the bus:

```sh
echo "front door opened" > /mnt/1wire/telegram/send
cat /mnt/1wire/telegram/send     # sent / failed / dropped / queued
```

From a script: `ow.notify("front door opened")`.

A picture goes through `telegram/photo`: the first line is the URL, an
optional second line the caption; from a script `ow.notify_photo(url,
caption)`. The plugin downloads it (http or https, redirects are not
followed, at most 10 MB) and uploads it. `"photo_insecure": true` in
the config skips the certificate check of that download only, for a
camera with a self-signed certificate.

```sh
printf 'http://cam/snap.jpg\nDoorbell' > /mnt/1wire/telegram/photo
```

 A failed send is
retried a few times and then dropped with a warning in the log.

### Receiving

With `"receive": true` the plugin also reads the messages sent to the
bot (long polling of `getUpdates`). Only text messages of the
configured `chat_id` count, all others are ignored. The first word of
a message picks a route; the rest of the message, or the route's fixed
`value`, is written to the route's file. Messages without a route go
to `default` (`alexa/announce` unless set; `""` ignores them).

```json
"telegram": { "token": "...", "chat_id": "-100123456", "receive": true,
    "routes": { "s": "alexa/say",
                "l": "29.0702F8FD66775E/level.0",
                "p": { "file": "presence/run", "value": "1" } },
    "default": "alexa/announce" }
```

| Message | Written |
|---|---|
| `s Küche: Essen ist fertig` | `alexa/say` ← `Küche: Essen ist fertig` |
| `/l 30` | `29.0702F8FD66775E/level.0` ← `30` |
| `p` | `presence/run` ← `1` |
| `Bin in 10 Minuten da` | `alexa/announce` ← the whole text |
| `?` or `/help` | answered with the list of routes |

Words match without case, a leading `/` and an `@botname` suffix, so
Telegram bot commands work too. A write that fails is answered in the
chat. Messages older than 5 minutes, sent while in10dfs was down, are
dropped. `telegram/send` then also shows `received / routed / ignored`.

Notes:
- Only one client may poll a bot. If another one does, e.g. an
  ioBroker telegram adapter with the same token, Telegram answers 409
  and `telegram/send` shows `receive error: another client polls this bot`.
- In a group, a bot with privacy mode on (the default) only gets
  messages starting with `/`. Turn it off with @BotFather
  (`/setprivacy`), or use `/` commands.
- Everyone in the chat can use the routes, so only route to files you
  are fine with them writing.

To get device problems in Telegram, load [warnings.js](warnings.js) with
the jsengine: `crc_failed` goes out at once, the noisier `crc` at most
once per device and ten minutes, with a count of the repeats.

## web

A small web page for phone and desktop: a card per room with its
lights, heating and other outputs to switch (a slider 0..100 % for a
PWM output), its inputs (motion, contacts), its temperature and
humidity, plus "all lights off". Two
tabs (more: "Devices" and "Logs", below): "Home" for the whole house, "Rooms" for the room cards (the tab
is kept in the address, `#rooms`). Home shows:

- the weather, with [weather.js](weather.js) running: the temperature
  now, today's minimum and maximum, rain, the chance of rain and
  sunshine (read from `status/weather` every 10 s)
- the power now and the energy counted, with a power meter (the
  Arduino on I2C, `ard_i2c`). The power is worked out from the time
  between two impulses (2 Wh each) and capped by the time since the
  last one, so it falls when no impulse comes
- what is on: the lights and the heating, and the range of the indoor
  temperatures and humidity

Humidity is shown for sensors that send it (owSlave); a real DS18B20
has none. Nothing is
generated: the page is built from the roles and rooms of the pins and
the rooms of the sensors as they are when it is loaded, a room set
later shows up on the next update. Changes reach open pages at once as
server-sent events, temperatures within ten seconds.

```json
"web": { "port": 8080, "bind": "", "root": "/usr/share/in10dfs/web", "auth": "",
         "cert": "", "key": "" }
```

All of it is optional. `bind` is an address to listen on, empty for
all; `auth` is `user:password` for HTTP basic auth. Anyone who reaches
the port can switch, so keep it in the LAN or set `auth` (it is
readable below `settings/plugins/web/` like every plugin setting).
Without HTTPS the password goes over the network readable.

### Cards of other plugins (Devices tab)

Any plugin or script can put cards on the page: a file of its own
below `web/` (e.g. `web/fritzbox`) that reads as a card or a list of
them. The "Devices" tab shows them, it is there only while one exists.

```json
[ { "title": "Network", "order": 20,
    "rows": [ { "label": "WLAN", "on": true, "switch": "fritzbox/wlan" },
              { "label": "anna", "value": "home since 18:05", "on": true },
              { "label": "Internet", "value": "2.7 Mbit/s" } ] } ]
```

A row has a `label` and a `value` (text or a number), optionally `on`
(a dot, coloured when true) and `switch`: a file, the row is a switch
then and writes `1` or `0` to it - only files a card names can be
written that way. Cards are sorted by `order` (100 without), read every
2 seconds and right after a switch; at most 16 KB a file, 64 rows a
card. From a script:

```js
ow.file_add("web/pump", 1024);
function onRead(path) {
    if (path == "web/pump")
        return JSON.stringify({ title: "Pump", rows: [
            { label: "Running", on: running, switch: "pump/on" } ] });
}
```

[fritzbox.js](fritzbox.js) shows the network with the WLAN switch, the
people and the watched devices there.

### Heating tab

With [heating.js](heating.js) running, the "Heating" tab shows its
`heating/state`, read every 5 seconds:

- the mode (Off / Shadow / On, switching to On asks first: only one
  control may drive the relays), today's day type, the presence from
  `fritzbox/home`, the vacation switch;
- per room the temperature and humidity, the target and why (profile,
  preheating, boost, nobody home, window open, ...), whether it heats
  and since when, the minutes on today (what it would have been in
  shadow mode), each relay (in shadow mode what it would be and what
  it is), the next zone and today's profile as a bar over the day;
- boost buttons (+K for 30 min, 1 h, 2 h; the room's `boost` kelvin)
  and, while one runs, the minutes left and "End boost".
- "Not in use" / "In use again" per room (`heating/<room>/absent`).

The profiles are set in the options, not on the page. The page writes
text only to the files the state names in its `controls`, below
`heating/` only.

### Settings tab

The "Settings" tab lists every setting: the daemon's (`log`, `poll`,
`save_interval`), each plugin's and each script's options, with their
defaults and docs as the plugin's `options_schema()` or the script's
`OPTIONS` declares them (a plugin or script without one shows what is
set). Bold is set, grey the default; a change is written when the field
is left, as a write to its file below `settings/` would, and checked
against the declaration first (a number in its range, one of the
`enum`). Clearing a field writes the default.

Not from the page: settings marked `web: false` (the web plugin's
address, certificates and `auth`, the rooms of heating.js, a script's
path, ...), lists and objects not declared, and the secrets show as
`********` only - a new one can be typed in. `"settings": "ro"` in the
web plugin's options shows them read only, `"off"` hides the tab. The
page can change how the house behaves: give it an `auth`.

| request | |
|---|---|
| `GET /api/settings` | `{"mode": "rw", "plugins": [{"name", "schema", "options"}], "errors": {"<plugin>/<path>": "..."}}`, the daemon first as `in10dfs` |
| `POST /api/settings` | `{"plugin": "jsengine", "path": ["heating", "options", "early_off"], "value": "0.3"}`; 400 with `{"error"}` for a value the setting does not take, 403 for one the page must not change |

### Logs tab

The "Logs" tab shows the newest daily report (an older one from the
list), the system journal of yesterday and of today so far, with a
filter for lines. They are plain text, so they can be fetched with
`curl` as well, e.g. by a script that has them read by a tool:

| Path | Text |
|---|---|
| `GET /api/logs` | `{"reports": ["2026-12-10", ...]}`, newest first |
| `GET /api/logs/report` | the newest daily report |
| `GET /api/logs/report/2026-12-09` | the report of that date |
| `GET /api/logs/journal/yesterday` | `journalctl --since yesterday --until today` |
| `GET /api/logs/journal/today` | `journalctl --since today` |

The reports are the files `<date>.txt` in `reports`
(`/var/lib/in10dfs/reports`), which daily-report.py writes. A journal
longer than 4 MB is cut to its end; journalctl gets 15 s, the page
waits for it meanwhile. The journal holds everything the system logs,
so it is readable by anyone who may open the page: set `auth`, or
`"logs": false` to switch the tab off.

```json
"web": { "logs": true, "reports": "/var/lib/in10dfs/reports", "journalctl": "journalctl" }
```

### Sparklines

The Power card and the temperatures show the last 24 h as small lines
(hover: min-max). They come from the InfluxDB of the [influx](#influx)
plugin, so only what it stores (by default the power and the
temperatures) and only once it has stored it:

| Request | Answer |
|---|---|
| `GET /api/history` | `{"from": ms, "step": 1800000, "power": [W x 48], "temps": {"<sensor>": [°C x 48]}}`, `null` where nothing is known; the last step is the running one. 404 without `influx`, 502 when the InfluxDB does not answer (not asked again for a minute) |

The answer is kept for 5 min, the page asks every 5 min.

```json
"web": { "influx": "http://localhost:8086", "influx_db": "in10d" }
```
`"influx": ""` switches them off. Only plain `http://host:port`.

### HTTPS

With `cert` and `key` (PEM files) the port speaks HTTPS only. If they
cannot be loaded the plugin does not start, it never falls back to
plain HTTP; the reason is in the log. Needs OpenSSL at build time.

For the LAN without a domain, [web-cert.sh](web-cert.sh) makes a small
CA of its own and a certificate for the board's name, `<name>.local`
and its IPv4 addresses:

```sh
sudo /usr/share/doc/in10dfs/scripts/web-cert.sh      # or: web-cert.sh in10d 192.168.1.20
```

```json
"web": { "port": 8443, "cert": "/etc/in10d/web/web.crt", "key": "/etc/in10d/web/web.key" }
```

Then install `/etc/in10d/web/ca.crt` (never `ca.key`) on each phone.
The plugin can hand it out itself over plain HTTP:

```json
"web": { "port": 8443, "cert": "/etc/in10d/web/web.crt", "key": "/etc/in10d/web/web.key",
         "http_port": 8080, "ca": "/etc/in10d/web/ca.crt" }
```

Open `http://<board>:8080/` on the phone: a page to download the
certificate, how to install it and its SHA-256 fingerprint, then a
button to the HTTPS page. That port serves nothing else, every other
path is redirected to HTTPS, and it is only opened together with
HTTPS. A plain download can be swapped on its way, so compare the
fingerprint the phone shows (Android while installing, iOS in the
profile's details) with the one `web-cert.sh` printed on the board.
Set `http_port` back to 0 once the phones are done. The CA is limited to exactly these names and
addresses, a phone that trusts it trusts nothing else because of it.
The board needs a fixed address (a DHCP reservation), the page is
opened as `https://<name or address>:8443/`. Run the script again
before `web.crt` runs out (825 days) and touch
`/mnt/1wire/settings/plugins/web`: the CA stays, the phones need
nothing new.

A pin shows up with a role (`light`, `heating`, ...) and is in the
card of its room; pins and sensors without a room are under "Other".
A sensor gets its room with `echo kitchen > /mnt/1wire/<rom>/room`.

The API, for anything else that wants it:

| request | |
|---|---|
| `GET /api/state` | `{"rooms": [{"name", "outputs", "inputs", "temps"}], "meters": [{"rom", "name", "power", "total", "today", "today_partial", "yesterday", "yesterday_partial"}], "weather": {"tmin", "tmax", "temp", "rain", "rain_prob", "sun", "clouds", "fetched"}, "panels": [{"id", "title", "order", "rows"}], "heating": {...}}`; a temp has `hum` (null without), a meter `power` in W (null before the first impulse) and `total` in Wh, `today` (up to now) and `yesterday` in Wh (null if unknown, `_partial` if in10dfs did not count all of the day), `weather` is null without weather.js, `heating` is `heating/state` of heating.js (null without) |
| `GET /api/events` | the same as server-sent events, on every change |
| `POST /api/pin` | `{"rom": "29.0701F8FE6677F4", "pin": 2, "on": true}`, outputs with a role only; a PWM output also `{"rom": ..., "pin": 3, "level": 40}` (0..100) |
| `POST /api/role` | `{"role": "light", "on": false}`, every output of that role |
| `POST /api/file` | `{"path": "fritzbox/wlan", "value": false}`, the switch of a card; `{"path": "heating/buero/boost", "value": "60 2"}`, text (32 characters at most) for a file `heating/state` names as a control; 403 for any other file |

The page is [web/index.html](../web/index.html), no framework; any
other file in `root` is served as well. With its
[manifest](../web/manifest.webmanifest) and home icon it can be put on
a phone's home screen and opens like an app, without the browser bar.
iOS (Safari, "Add to Home Screen") does that over plain HTTP as well;
Chrome on Android installs a real app only over HTTPS with a trusted
certificate (see above), over HTTP "Add to Home screen" gives a
shortcut that opens in the browser. The
manifest and icons are served without `auth`, browsers fetch them
without credentials.

## alexa

The Echos speak, announce and set their volume, through the web API of
the Alexa app, as ioBroker.alexa2 does. The API is not official: Amazon
may change it, and it needs the internet. Built with libcurl and
OpenSSL.

```sh
echo "Essen ist fertig"        > /mnt/1wire/alexa/say        # the default Echo
echo "Küche: Essen ist fertig" > /mnt/1wire/alexa/say        # that Echo
echo "Die Haustür ist offen"   > /mnt/1wire/alexa/announce   # all Echos, with the chime
echo "Küche: 40"               > /mnt/1wire/alexa/volume
```

An Echo is named as in the Alexa app; `status/alexa` lists them. A
longer text is spoken in parts of 250 characters, a decimal point is
read as a comma (not for English).

**Login**, once (password and second factor; no program can do that
for you):

1. `cat /mnt/1wire/alexa/login` gives a URL; open it in a browser.
2. Log in. It ends on an empty or "not found" page whose address starts
   with `https://www.amazon.com/ap/maplanding?`.
3. Copy that whole address and write it:
   `echo '<address>' > /mnt/1wire/alexa/login`

The plugin registers as a device "in10d" of the account and keeps a
refresh token in `state_file` (mode 600, written at once). Its session
cookies are renewed every 4 days. To log in again write `new` to
`alexa/login`; to log out remove the device in the Amazon account and
delete the file.

| Option | Default | |
|---|---|---|
| `device` | the first Echo | the Echo of `alexa/say` without a name |
| `domain` | `amazon.de` | the account's Amazon site |
| `language` | `de-DE` | |
| `state_file` | `/opt/lib/in10dfs/alexa.json` | the login, secret |

## hue

The lights for Alexa: the plugin acts as a Hue bridge on the LAN, the
same as Tasmota's Hue emulation. An Echo finds it with "Alexa, discover
devices" and switches the lights directly, without a skill or an
account of ours.

```json
"plugins": {
    "hue": { "names": { "29.0501FAFE66779D/1": "Fernseher" } }
}
```

Every output pin with role `light` is a lamp, named like the pin with
spaces for underscores (`Büro_Schrank` is "Büro Schrank"). A PWM
pin can be dimmed ("Alexa, Bild auf 30 Prozent"), a plain one only
switched on and off. Options, all optional:

| Option | Default | |
|---|---|---|
| `roles` | `["light"]` | the roles offered, e.g. `["light", "socket"]` |
| `exclude` | `[]` | pins left out, as `"<rom>/<pin>"` |
| `names` | `{}` | another name for Alexa, by `"<rom>/<pin>"` |
| `ip` | `""` | the address given to the Echo; by default the one its search came in on |
| `port` | `80` | the Echo only asks port 80; another one is for tests |
| `ssdp_port` | `1900` | the same |

Port 80 has to be free on the board: not the web plugin's port, not
ioBroker's. A light keeps its id as long as rom and pin stay the same,
so a renamed pin is renamed in the Alexa app too, after another
discovery. `status/hue` lists the lights with their ids, and how often
the Echo searched, asked and switched - the place to look when
discovery finds nothing. Anyone in the LAN can switch the lights this
way, as with a real bridge.

## influx

Writes every event line and data point (see `ACT_EVENT`) to an
InfluxDB 1.x, for graphs and dashboards, e.g. Grafana. Each becomes one
line of the line protocol with the time it happened:

```
temp,dev=wohnzimmer val=20.75 1734600000000
output,role=light,room=wohnzimmer,name=Bild,dev=29.0301FCFE667726,pin=0 on=1 1734600001000
meter,dev=control w=230,total=8684670 1734600002000
```

The keys in `tags` (room, dev, name, role, pin, ...) become tags; every
other value is a field, a number as a number, anything else as a string
(`hum="50>33"`). An event without any `key=value` gets the field `n=1`.
`meter` is the power at each meter impulse (W), with the meter count
(Wh) as `total`; the energy per hour is
`non_negative_difference(last("total"))` grouped by 1h.

```json
"influx": { "url": "http://localhost:8086", "db": "in10d" }
```

| option | default | |
| --- | --- | --- |
| `url` | `http://localhost:8086` | the InfluxDB, 1.x API |
| `db` | `in10d` | made with `CREATE DATABASE` when missing |
| `user`, `password` | empty | with authentication only |
| `interval` | 10 s | between two writes |
| `max_buffer` | 20000 | lines kept while it can't write; older ones are dropped |
| `kinds` | `["meter", "power", "temp", "load", "loads"]` | only these kinds: the power at each impulse, per hour and per day, the temperatures and the devices of loads.js. Add e.g. `"heating"`, `"output"`, `"window"`, `"weather"` for the other dashboard panels; `[]` writes all |
| `skip` | `[]` | kinds left out, e.g. `["input"]` |
| `points` | true | the data points too (meter), not only the logged events |
| `tags` | room, dev, name, role, pin, rom, reason, via, by, why, user, device, press, shadow, phase | the keys written as tags |

While the database can't be reached the lines wait in memory and the
time between tries grows up to 5 minutes; a batch the database refuses
as bad (HTTP 400) is dropped, so it can't block the rest.
`cat /mnt/1wire/status/influx` shows what was sent, what waits and the
last error. Built only with libcurl.

A starter Grafana dashboard (temperatures, heating targets and relays,
power, energy per hour, lights, outside, windows) is in the deploy
repository, `grafana/in10d-dashboard.json`; import it and pick the
InfluxDB data source.

## Script options

A script entry in the jsengine config can carry options of its own:

```json
"jsengine": { "scripts": [
    "/opt/lib/in10dfs/astro.js",
    { "path": "/opt/lib/in10dfs/door_bell.js",
      "options": { "camera_url": "https://cam/snap", "caption": "Doorbell", "quiet": 10 } }
] }
```

A plain path and an object may be mixed; a single script without
options is still saved as `"script": "<path>"`. The script reads them
with `ow.config("quiet", 10)`: the second argument is the default for an
option that is not set. Each script is a directory below the plugin
named like its file without `.js` (`_2`, `_3` for a repeated name):

```sh
ls   /mnt/1wire/settings/plugins/jsengine/door_bell          # path options
cat  /mnt/1wire/settings/plugins/jsengine/door_bell/options/quiet
echo 30 > /mnt/1wire/settings/plugins/jsengine/door_bell/options/quiet
touch    /mnt/1wire/settings/plugins/jsengine/door_bell/options/new   # then write it
```

### Declaring the options

A script tells which options it has, with their defaults, in a global
`OPTIONS` (`var`, `let` or `const`). Then every option has its file
below `options/`, set or not (reading one not set gives the default),
a write to one not set sets it, and the web page's Settings tab lists
them:

```js
var OPTIONS = {
    quiet:   { default: 10, type: "number", min: 0, unit: "s", doc: "between two pictures" },
    caption: { default: "Doorbell", type: "string" },
    token:   { default: "", type: "string", secret: true },
    boost:   { kelvin:  { default: 2, type: "number" },     // a group: a directory
               minutes: { default: 60, type: "number" } },
};
```

A setting is an object with `default` (or `type`): `type` is
`number`, `string`, `bool` or `json` (lists, objects; from the default
when left out), and optionally `doc`, `unit`, `min`, `max`, `enum`
(the values it takes), `secret: true` (masked on the page) and
`web: false` (not changed from the page). A `json` setting is one
file below `settings/` with its JSON; with `tree: true` an object of
it is a directory of its keys instead, e.g. heating.js's `rooms`
(`rooms/wohnzimmer/solar`). Any other object is a group.
`ow.config()` still returns only what is set: keep the defaults of
`OPTIONS` and of the `ow.config()` calls the same.

A write is live: the script's next `ow.config()` sees it, without a
reload. `path` is read only. A script can set its own options too, with
`ow.config_set()`, e.g. a state it should keep over a restart. Like
everything else in the config they are saved when in10dfs stops, not
when they are set; a power cut loses them.
