# norns, performance fork

unofficial, experimental fork of [monome/norns](https://github.com/monome/norns), maintained by Daniel Rigler and modified since december 2026. based on v3.0.2 plus the changes in monome main up to 29 december 2026. for the official version and for support, use the original.

> **ai-assisted code:** the changes in this fork are not entirely Daniel's own work. they were written with Claude, an ai assistant by Anthropic, under Daniel's direction. norns itself is made by [monome](https://monome.org) and its contributors.

compared to monome main:

**bugs fixed**
- restart no longer gets stuck on "restarting.": norns closes its connections to jack before it stops, and jack is restarted too. this also helps after an ssh logout
- restart and sleep are no longer held up by a running script command or a script error
- the emergency restart (hold K3, K2 and K1 for 10 seconds) also restarts jack
- encoders: fast turns no longer lose steps, and no longer write outside their memory
- softcut: loading more audio than fits no longer writes past the end of the buffer
- softcut: reading past the end of a file gives silence instead of leftover audio
- softcut: recording without playback no longer sends undefined values to the output filter
- softcut: a voice that runs past the very end of the buffer no longer sounds distorted
- a full screen of single pixels, like the noise in uhf, no longer overflows the queue of drawing commands. before, a white flash was shown and the picture was lost
- images: freeing an image that is still being drawn is safe
- screenshots wait until the drawing is finished
- one `screen.restore()` too many no longer stops all drawing until the next restart
- the boot animation and a starting script no longer draw at the same time from two threads
- the info page (K2 in the main menu) no longer shows "!!!" for audio dropouts from before it was opened, such as those while norns starts or an engine loads
- the connection to maiden no longer uses a full cpu core when norns or sclang closes its output while stopping
- clocks: cancelling a clock just when it is due no longer causes an error

**audio optimizations**
- softcut works in blocks instead of single samples: playback, recording, crossfades, speed changes and filters, stopped and very slow tapes too. finished level and rate changes, stopped heads and unused filters are skipped
- reverb rewritten to work in blocks, it sleeps while there is nothing to hear
- compressor rewritten to work in blocks, it calculates only while it reduces the level
- mixer skips silent inputs, unchanged levels and needless copies
- samples are read front to back without seeking, compressed files load much faster
- clearing a softcut buffer touches only the parts that were used
- softcut position updates are sent when the position changes instead of being checked all the time
- the level and pitch trackers in supercollider run only while a script or an engine uses them

**screen optimizations**
- frames are shown as soon as the script has finished drawing instead of at the next tick. half-finished frames, from more than one `screen.update()` in a redraw, are not shown
- only the changed rows are sent, the display sleeps until there is something new
- a frame with the same drawing calls as the one before is dropped without waking the drawing thread
- drawing calls are written directly into the queue of the drawing thread and handed over in batches
- rectangles (filled, outlined, smooth), straight lines and blend modes are drawn without cairo
- letters and small shapes are remembered and copied instead of being drawn again, even if they repeat within one frame. each one is first compared with what cairo draws, pixel by pixel, and cairo keeps drawing where they would differ
- text sizes are remembered instead of waiting for the screen each time

**script optimizations**
- lua 5.3.6 is built in and tuned for the cpu: faster numbers, tables, comparisons and strings
- the main loop of lua is reworked: faster loops, function calls, `pairs`, `ipairs`, `table.insert` and `table.remove`
- names of fields, methods and global variables are found by direct instructions with a precalculated hash
- the global variables and functions of a script are found without a function call
- engine commands and osc messages are sent with less work, osc destinations given as ip address stay open
- lua garbage is collected while norns has nothing else to do
- reading and setting params takes less than half the work
- the script list appears at once and is refreshed in the background

**input, clock and system optimizations**
- encoders and keys no longer start a new screensaver thread on every step
- clock events fire closer to their due time and wake the clock thread only once
- grid and arc leds are sent only when they change
- midi and crow clock outputs run only when they are switched on
- level meters and tape positions are sent only when they change
- idle threads sleep until there is something to do, ableton link sleeps while it is off

**other changes**
- no startup sound
- shorter fade after the boot animation

**measured**

| | cpu work compared to v3.0.2 |
|---|---|
| the whole norns program, no script running | -88%, -86% with a signal at the input |
| the same with awake / dreamsequence / less-concepts | -85% / -86% / -91% |
| the same with fall / otis / uhf | -87% / -89% / -92% |
| the same with graintopia / orca / arcologies | -76% / -76% / -75% |
| the same with flora / twins | -71% / -59% |
| softcut, 6 voices playing | -97% |
| softcut, 6 voices playing and recording | -95% |
| softcut, 6 voices with different speeds / changing speeds | -92% / -87% |
| softcut, 6 voices with stopped tape | -95% |
| mixer with reverb | -83% |
| mixer with compressor | -73% |
| encoder step, the part norns does | -83% |
| key press, the part norns does | -88% |
| drawing calls | -71 to -83% |
| `params:get` and `params:set` | -55% / -52% |
| 17 scripts from the community, everything they do per frame | -36 to -67% |

wakeups while idle: about 2270 per second before, 850 now, 740 of them come from jack. all of this was counted against v3.0.2 on an emulated arm cpu (cpu work = instructions), not on a real norns. the sound engines of the scripts run in supercollider, a separate program. they are not part of these numbers and need as much cpu as before.

each change is a separate commit: [see them here](https://github.com/danielrigler/norns/compare/main...perf)

**install on norns**

needs norns 3.0.2 (version 260819) or newer, it does not start on 2.x. to check:
```
cat ~/version.txt
```
if the number is lower, install the beta first: go to SYSTEM > UPDATE, hold K1 and press K3, choose beta with E2, press K3.

then:
```
cd ~
git clone --recursive -b perf https://github.com/danielrigler/norns.git norns-perf
cd norns-perf
./waf configure --release && ./waf build --release -j2
sudo cp -r image/config/etc/systemd/logind.conf.d /etc/systemd/
./build/norns/norns --check && cd ~ && mv -T norns norns-stock && mv -T norns-perf norns && sudo reboot
```
to go back to the original:
```
cd ~ && mv -T norns norns-perf && mv -T norns-stock norns && sudo reboot
```
a system update from the norns menu replaces this version with the official one.

**update on norns**

only if this version is already installed. after a fresh system install, follow the steps above.
```
cd ~/norns
git pull && git submodule update --init --recursive
./waf configure --release && ./waf build --release -j2
./build/norns/norns --check && sudo reboot
```

**follow a new norns version** (v3.0.3 as an example)
```
git switch perf
git fetch https://github.com/monome/norns.git tag v3.0.3
git merge v3.0.3
git push
```

the reverb is a rewrite of the zita_rev1 reverb from the faust libraries that norns uses. same license as norns, [GPLv3](LICENSE.txt).

---

# norns
_changes. travels. is open to possibilities._

**norns is primarily intended to run on a pi-based sound computer designed by [monome](https://monome.org/norns).**

norns is many sound instruments. it connects to grids, MIDI, and other objects. norns lets you define its behavior with scripts and DSP.

## quick reference

```
git clone https://github.com/monome/norns.git
cd norns
git submodule update --init --recursive
./waf configure --release
./waf build --release
```

(NB: the `--release` flag creates builds specifically for armv8/cortex-a53 instruction set, meaning optimized for rpi3 and compatible with rpi4. It also enables aggressive compiler optimizations. Omit flag if you need debug symbols or to build for a different architecture. It does need to supplied to both configuration and build steps.)

## documentation
- [user docs](https://monome.org/docs/norns)
- [API docs](https://monome.org/docs/norns/api)
- [building and execution](readme-setup.md)
- [discussion and help](https://llllllll.co)

## related
### supporting repositories
- [maiden](https://github.com/monome/maiden/) | editing interface
- [softcut](https://github.com/monome/softcut-lib) | sample-cutting editor part of `matron`

### tools
- [norns disk image](https://github.com/monome/norns-image) | raspbian-based disk image
- [monome linux kernel](https://github.com/monome/linux/) | custom, monome-flavored linux kernel
- [DIY shield instructions](https://github.com/monome/norns-shield) | the DIY open-source hardware variant


## contributing

this codebase was written by humans and we intend to keep it maintainable and understandable by humans.

see [CONTRIBUTING](https://github.com/monome/norns/blob/main/CONTRIBUTING.md)


## acknowledgments

`matron` (control system) and `crone` (audio system) were created by [@catfact](https://github.com/catfact). `maiden` (editor) was created by [@ngwese](https://github.com/ngwese). Each grew with contributions from [@artfwo](https://github.com/artfwo), [@antonhornquist](https://github.com/antonhornquist), [@simonvanderveldt](https://github.com/simonvanderveldt),[@ranch-verdin](https://github.com/ranch-verdin), [@pq](https://github.com/pq), [@markwheeler](https://github.com/markwheeler), [@csboling](https://github.com/csboling), [@dewb](https://github.com/Dewb), [@tlubke](https://github.com/tlubke), [@colinmcardell](https://github.com/colinmcardell) and many others.

norns was initiated, designed, and variously coded by [@tehn](https://github.com/tehn) (monome).
