# SIGA/ALTO interlock firmware V7 for two faces

The front shows the confirmed SIGA/ALTO state and the rear shows the opposite
word. Both faces show ALTO during startup and interlock changeover. SIN SEÑAL
and FALLA appear on both faces with the same timing. The existing inputs
determine the front state, and the renderer uses that state for both faces.

## What changed

| File | Change |
|---|---|
| `main/main.c` | `APP_MODE` selects `APP_INTERLOCK` (default) or `APP_SELF_TEST` for panel test patterns. |
| `main/interlock_logic.hpp` | The decision rules, plain C++ with no ESP-IDF calls, tested on a PC (`test_host/`). |
| `main/button_toggle.hpp` | The push-button build's toggle rules, plain C++ with no ESP-IDF calls, tested on a PC (`test_host/`). |
| `main/siga_alto_interlock.cpp/.h` | Reads GPIO34 (SIGA) and GPIO36 (ALTO) every 10 ms, selects both faces from the front state, and feeds the watchdog. Keeps the FALLA latch in RTC memory and gives both faults priority over bench demos. Shows FALLA if either task cannot register with the watchdog. The build stops if sdkconfig disables the watchdog, sets a timeout over 2 s, delays the panic reboot or halts on panic. |
| `main/signal_screens.cpp/.h` | Draws the two 64 × 64 faces in one frame and presents them with a single buffer swap. |
| `main/Kconfig.projbuild` | **Input** chooses the interlock contacts (default) or a push button on IN1 (`CONFIG_SIGA_ALTO_INPUT_BUTTON`) at build time. `CONFIG_SIGA_ALTO_ENABLE_DEMOS` adds BOOT mode selection, for the interlock input only, and defaults to off. |
| `components/led_panel/led_panel.h` | Four 64 × 32 panels form two faces. `PIN_SIGA_IN` = GPIO34, `PIN_ALTO_IN` = GPIO36, `PIN_MENU` = GPIO0 (BOOT for bench demos). |
| `components/led_panel/led_panel.c` | `refresh_task` registers with the task watchdog, feeds it every frame, and reports the result through `led_panel_refresh_watched()`. |
| `sdkconfig` | Task watchdog on: 2 s timeout, reboot on timeout, IDLE check off on CPU0 (`refresh_task` never yields), on for CPU1. Flash size 4 MB, matching the chip. |

## Wiring

### Four HUB75 panels

Use four matching 64 × 32, 1/8-scan HUB75 panels. Mount two upright panels per
face, as viewed from that side. Use this HUB75 data-chain order.

```text
ESP32 → front top → front bottom → rear top → rear bottom
```

For each panel-to-panel cable, connect **OUT** on the upstream panel to **IN**
on the next. One HUB75 data chain uses the existing ESP32 output pins. Supply
5 V and GND to each panel through its power connector and share logic ground
with the ESP32. Size the supply and power wiring for the four-panel load.

The driver treats the chain as a 64 × 128 canvas. Front rows are 0–63 and rear
rows are 64–127. Both 64 × 64 faces use their own center. The driver's two
packed framebuffers use 48 KiB of static RAM in total.

### Interlock inputs

Field side, 12 V loop, a 4-wire cable to the interlock (one +12 V wire and one
return per contact).

- +12 V → white → interlock SIGA contact → green → IN1
- +12 V → black → interlock ALTO contact → red → IN2
- Opto board COM → reverse-polarity diode → 0 V

Logic side.

- OUT1 → 1 kΩ → GPIO34, 47 kΩ from GPIO34 to 3.3 V
- OUT2 → 1 kΩ → GPIO36 (VP), 47 kΩ from GPIO36 to 3.3 V

Take SIGA and ALTO from two separate interlock outputs that each close only to
assert their state. Do not use the NO and NC of one changeover relay: if that
relay welds, its NO/NC pair still looks like a valid SIGA.

## Behaviour

| Front decision | Front face | Rear face |
|---|---|---|
| Startup or changeover before confirmation | ALTO | ALTO |
| SIGA-only steady for 30 ms | SIGA | ALTO |
| ALTO-only steady for 30 ms | ALTO | SIGA |
| Both contacts open for 500 ms | SIN SEÑAL alternating with ALTO | SIN SEÑAL alternating with ALTO |
| Both contacts closed for 500 ms | Latched FALLA alternating with ALTO | Latched FALLA alternating with ALTO |
| GPIO or watchdog setup fault | Latched FALLA alternating with ALTO | Latched FALLA alternating with ALTO |

An invalid contact pair immediately selects ALTO on both faces. The fault
screens alternate between stationary white text and moving red ALTO every
second. SIN SEÑAL clears when a valid contact state returns.
A contact FALLA stays latched until the firmware sees SIGA-only and ALTO-only
for at least 1 s each, in either order. A both-open gap or a both-closed overlap
under 500 ms interrupts the current hold and preserves any state that already
qualified. Another 500 ms of both closed discards recovery progress. After the
second state qualifies, the display follows the live contacts. The serial log
records the latch and `FALLA cleared after full input cycle`.

The FALLA latch and its cause survive a watchdog or panic reboot when RTC memory
is retained. A reboot starts the recovery sequence from scratch. A power-on
reset (including EN) clears the latch. Retention through a brownout still needs
a board test. A fault caused by failed GPIO setup or watchdog registration
requires repair and EN or a power cycle, even after a valid contact cycle.

A contact stuck closed produces "both closed" when the interlock switches to
the opposite state. Both faces go to ALTO at once and latch FALLA if both
contacts remain closed for 0.5 s. The stuck contact prevents one of the two
exclusive states from qualifying for recovery.

A contact or input stuck closed can still look like a valid state until the
opposite contact closes. For example, a stuck SIGA input can keep the front
green if the interlock loses power before a discrepancy exposes the fault.
The same limitation applies to the rear indication with a stuck ALTO input.
The independent interlock controls passage. An intermittent fault can clear if
it later produces both valid states.

## Normal operation

Mode 2 (moving interlock) is the sole display mode in the shipped build. It
starts on power-up and reset. The firmware ignores BOOT presses while running.

The panel driver starts at 100% brightness using its existing maximum OE duty
during each lit slice. The application starts the refresh task directly without
loading a brightness setting from NVS. Normal flashing is sufficient on boards
that previously saved a brightness level.

## Optional bench demos

For an isolated bench build, run `idf.py menuconfig` in the `src` project.
Under **SIGA/ALTO Display**, select **Enable bench demonstration modes**
(`CONFIG_SIGA_ALTO_ENABLE_DEMOS`), save, then rebuild and flash. Leave this
option off for field use because timed demos can show SIGA independently of the
contacts.

With demos enabled, the firmware starts in mode 2. Hold BOOT (GPIO0) for at
least 3 s, then release to move to the next mode.

| Sequence | Mode | Shows |
|---|---|---|
| 2 | Moving interlock | Moving SIGA/ALTO from the contacts |
| 3 | Timed, moving | Moving ALTO and SIGA alternating every 3 s |
| 4 | Timed, centred | Centred ALTO and SIGA alternating every 3 s |
| 1 | Centred interlock | Centred SIGA/ALTO from the contacts |

The sequence repeats from mode 2. A timed demo starts with front ALTO and
rear SIGA once an exclusive contact state is confirmed. The demos have no
mode timeout. Unconfirmed inputs, SIN SEÑAL, and FALLA take priority over the
timed screens on both faces. If FALLA recovery completes in a timed demo,
the firmware returns to mode 2 and follows the front decision. Use BOOT while
the firmware is running. Holding it during power-up or EN selects the ESP32
download mode.

## Push-button build (optional)

A simple push button on IN1 can drive the sign instead of the interlock. The
choice is made at build time only: run `idf.py menuconfig` in the `src`
project, open **SIGA/ALTO Display → Input**, select **Push button on IN1**
(`CONFIG_SIGA_ALTO_INPUT_BUTTON`), save, then rebuild and flash. Nothing at run
time, BOOT included, switches between the two inputs. Bench demos need the
interlock input.

Wire one momentary, normally open push button where the interlock's SIGA
contact goes: white (+12 V) and green (IN1, GPIO34). IN2 is not used; insulate
the red and black wires separately.

| Event | Front face | Rear face |
|---|---|---|
| Power-up, reboot, or the release after a 5 s hold | ALTO | ALTO |
| First press | SIGA | ALTO |
| Second press | ALTO | SIGA |
| Third press, and so on | SIGA | ALTO |
| Press held for 5 s, or the button's wires shorted | FALLA alternating with ALTO until released | FALLA alternating with ALTO until released |

A press counts once the button has been closed for 30 ms, and only after a
release that lasted 30 ms, so contact bounce and a press held through start-up
never count. The words move exactly as in the interlock build, and the faces
stay as they are while the button moves.

With a single wire, the firmware cannot tell a cut cable or an unplugged
signal plug from a released button: the faces keep their last state, which can
be front or rear SIGA, and the button no longer changes them. Include the plug
and cable in the periodic checks; a power cycle returns both faces to ALTO. A
setup FALLA works as in the interlock build. The start-up log reads
`SIGA/ALTO firmware V7 (two faces, push-button build) - 100% brightness`, then
`GPIO34 = push button (active-low, external pull-up). GPIO36 is not used`.

Bench test for the push-button build:

1. Power up with the button released: both faces show ALTO.
2. Press: front SIGA, rear ALTO. Press again: front ALTO, rear SIGA. Press a
   third time: front SIGA, rear ALTO. Each word moves, and the faces do not
   flicker on release.
3. Press quickly several times in a row: each press makes exactly one swap.
4. Hold the button for 5 s: FALLA until it is released, then ALTO on both faces.
5. Unplug the signal plug: the faces stay as they were, as expected with one wire.

## Bench tests (two switches in place of the interlock)

1. Power up with both switches open. Both faces show ALTO, then SIN SEÑAL
   alternating with ALTO.
2. Close SIGA only and verify front SIGA and rear ALTO. Close ALTO only and
   verify front ALTO and rear SIGA. Check that both words are upright and
   centered on their own faces.
3. Use the relay simulator's `gap20` and `overlap20` commands. Both faces
   should show ALTO through the changeover and present the new indications
   after 30 ms of the new exclusive state.
4. Close both for more than 0.5 s to latch FALLA. Open both and verify FALLA
   stays latched. Hold SIGA-only for at least 1 s and confirm it still stays
   latched. Then hold ALTO-only for at least 1 s and verify front ALTO, rear SIGA,
   and `FALLA cleared after full input cycle` in the log. Repeat in reverse order
   to confirm recovery to front SIGA and rear ALTO. Repeat with a 20 ms
   overlap and verify the fault still clears. Then hold both closed for
   at least 500 ms between the two holds and verify that a fresh cycle is
   required.
5. With front SIGA showing, unplug OUT2 and switch to ALTO. Both sides show
   ALTO, then SIN SEÑAL.
6. Unplug the field cable and check SIN SEÑAL on both faces. Reconnect it
   and check that the confirmed mirrored pair returns.
7. Watchdog: temporarily add `vTaskDelay(pdMS_TO_TICKS(5000));` inside the loop in
   `run_siga_alto_interlock()`. The log should show the task watchdog firing, then
   `Reset reason: task watchdog`, and the board reboots into ALTO. Time the gap from
   the hang to the first ALTO frame: the 2 s timeout plus the panic printout and boot.
   Repeat with FALLA showing first: it must still show after the reboot. Remove the
   line afterwards.
8. Brownout (optional): with FALLA showing, dip the ESP32 supply until the log shows
   `Reset reason: brownout`. FALLA should still show; if not, RTC retention through a
   brownout cannot be relied on with this supply.
9. In the normal build, hold BOOT for 3 s and release while the firmware is
   running on the bench. Verify moving interlock stays active and follows the
   contacts. The start-up log identifies the V7 normal build.
10. In an optional bench build, check the BOOT sequence and confirm that a
    timed demo keeps alternating past 10 min with healthy contacts. Latch FALLA
    in a timed demo and complete a recovery cycle to verify the return to
    mode 2. Verify SIN SEÑAL appears on both faces if the inputs open.

## Host tests

```
cd test_host
g++ -std=c++17 -Wall -Wextra -Werror -I../main test_interlock_logic.cpp -o test_interlock_logic
./test_interlock_logic
g++ -std=c++17 -Wall -Wextra -Werror -I../main test_button_toggle.cpp -o test_button_toggle
./test_button_toggle

cd sim
g++ -std=c++17 -Wall -Wextra -Werror -Istub -I../../main -I../../components/led_panel \
    sim_main.cpp ../../main/siga_alto_interlock.cpp ../../main/signal_screens.cpp -o sim
./sim

g++ -std=c++17 -Wall -Wextra -Werror -DCONFIG_SIGA_ALTO_ENABLE_DEMOS=1 \
    -Istub -I../../main -I../../components/led_panel \
    sim_main.cpp ../../main/siga_alto_interlock.cpp ../../main/signal_screens.cpp -o sim_demos
./sim_demos

g++ -std=c++17 -Wall -Wextra -Werror -DCONFIG_SIGA_ALTO_INPUT_BUTTON=1 \
    -Istub -I../../main -I../../components/led_panel \
    sim_main.cpp ../../main/siga_alto_interlock.cpp ../../main/signal_screens.cpp -o sim_button
./sim_button
```

`test_button_toggle` runs the push-button rules through the same input
decision the firmware uses, including 2.4 million random steps against a
reference model. `sim_button` runs the push-button build's loop: the first press
and later swaps, bounce, a press held through start-up or for 5 s, a cut cable
and a watchdog reboot, and checks that IN2 is never configured or read.

Both simulators run the real `run_siga_alto_interlock()` loop with ESP-IDF stubs.
The checks cover complementary front and rear screens, matching fault frames,
20 ms gaps and overlaps, contact recovery after a reboot, and watchdog setup
failure. The normal build verifies that BOOT cannot change the display mode.
The demo build also checks the BOOT sequence, timed demos lasting past 10 min,
and recovery back to mode 2. Pass an existing folder to either simulator to
save its 64 × 128 frames as PPM files with the front above the rear.

## Tuning

`MOTION_AMPLITUDE_PX` and `MOTION_PERIOD_MS` in `main/siga_alto_interlock.cpp`
set the moving text's motion. For bench builds, `MODE_HOLD_MS` sets the BOOT hold
and `TIMED_INTERVAL_MS` sets the time between SIGA and ALTO.

`TIMING` in `main/siga_alto_interlock.cpp` uses the defaults in
`main/interlock_logic.hpp` for the 30 ms confirmation of either direction,
0.5 s discrepancy, and 1 s per state during recovery.

In the push-button build, `BUTTON_TIMING` uses the default in
`main/button_toggle.hpp`: a 5 s held-press limit.
