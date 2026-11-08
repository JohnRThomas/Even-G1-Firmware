# Tests

> **To do (for a future agent): port these tests to this branch.** This directory is the copy from
> 1.6.7 and came along when 1.7.0 was rebased onto it; nothing in it has been adapted.
>
> - `unit/` names the 1.6.7 source layout (`src/ble/ble_proto.c`, `src/notify/`, `src/threads/`, ...).
>   It does not build against the restructured tree, so `tests/unit/run.sh` and the `unit` job of
>   `.github/workflows/tests.yml` fail here. The suites' source lists, include paths and fakes need
>   the new paths (`src/comm/`, `src/services/`, `src/ui/`, `src/drivers/`), and the hook
>   `ble_proto_test_reset()` of the old `ble_proto.c` has no counterpart in `src/comm/ble/proto*.c`
>   yet.
> - `reg/` works on the update zip and does not depend on the layout, but it is the older
>   recorded-reference suite; the current one is on branch `testing`.
> - On 2.0.0 the firmware speaks the G2 protocol: the G1 cases, vectors and references here do not
>   apply to it. Its regression suite is being written on branch `testing` (`tests/reg/g2reg`).
>
> Until that is done, the text below describes 1.6.7.

Two layers that answer different questions. The design, and the reasons behind it, are in
[PLAN.md](PLAN.md).

| | [unit/](unit/) | [reg/](reg/) |
|---|---|---|
| Runs | on the host: Zephyr ztest on `native_sim` (32-bit), one process per suite | in Renode: the whole firmware image on two lenses, with a virtual phone ([tools/simulator](../tools/simulator)) |
| Oracle | expected values written into each test by hand, from the protocol notes, datasheets, app logs and the source | the vendor v1.66 image: each scenario's reference in `reg/ref/` is recorded from it |
| Answers | is this function or handler correct, including for input the app never sends? | does the whole system behave like the vendor firmware for what the app does send, and does the hardware come up and fail the way it should? |
| Time | about 5 minutes for everything, 20 s for one suite | about a minute per scenario |
| Run it | on every change | before a release, and for changes that touch boot, the link, the display or a driver |

Shared by both: [cases/](cases/), one request packet per file as the official app sends
it, and [reg/app_sequence.md](reg/app_sequence.md), what the app sends after it connects.

## Unit tests

Needs the nRF Connect SDK version the firmware pins (`REQIURED_NCS_VERSION` in the top-level
`CMakeLists.txt`) under `~/ncs/v<version>` with its toolchain bundle in `~/ncs/toolchains`
(the layout `nrfutil toolchain-manager` creates), a host gcc that can build 32-bit programs
(`gcc -m32`: `gcc-multilib` on Debian/Ubuntu, `lib32-glibc` on Arch) and `gcov`.

```
tests/unit/run.sh                      # every suite
tests/unit/run.sh -s notifications     # one suite; -s repeats
tests/unit/run.sh --coverage           # also line and function coverage of src/ per file
tests/unit/run.sh -O build_unit_me     # another output directory (default build_unit/)
python3 tests/unit/tools/coverage.py build_unit --functions ble/ble_proto.c
python3 tests/unit/tools/audit_commands.py        # command ids in the app logs vs vectors and tests
```

`run.sh` sources `tests/unit/env.sh` itself. The exit status is 0 when every suite passed.

| Area | Suites |
|---|---|
| Phone protocol | `proto_dispatch`, `proto_session`, `dashboard`, `notifications`, `features`, `events`, `pkcs7`, `json`, `link` |
| Storage and utilities | `persistence`, `storage_drivers`, `util` |
| Screens and threads | `screen_state`, `display_threads`, `gui` (golden images), `canvas_position`, `audio` |
| Drivers and sensors | `panel`, `touch`, `imu`, `ahrs`, `light`, `nfc`, `power`, `buttons_gpio`, `ipc_watchdog`, `production_test` |
| The harness itself | `harness` |

Writing a suite: the comment at the top of [unit/common/harness.h](unit/common/harness.h)
describes the harness (fake glasses state, captured reply frames, controlled clock, reset
before every test), the comment at the top of
[unit/common/CMakeLists.txt](unit/common/CMakeLists.txt) how a suite selects firmware
sources and fakes, and the one at the top of
[unit/common/boards/native_sim_drivers.overlay](unit/common/boards/native_sim_drivers.overlay)
the emulated buses and chips for driver suites. Firmware sources are compiled unmodified,
with the lens's `char` signedness.

Rules:

- One behaviour per test, named for the behaviour (`test_0x39_running_app_echoes_request_plus_zero`).
  Use `test_` only as the prefix: twister strips every `test_` from a name.
- The expected value comes from a source other than the code under test, and a comment
  names it. A test never asserts "whatever the firmware returns today".
- No real hardware, Bluetooth or second lens. If a behaviour needs those, it is a
  regression scenario.

### Tests that pin a firmware defect

When the firmware does something other than what a test asserts as correct, the test stays
as written and is marked, with a comment describing the defect:

- `ZTEST_EXPECT_FAIL(suite, test)`: the test runs and fails on its assertion. Twister
  reports it as passed; it starts to fail when the defect is fixed, and the marker is then
  removed in the same change.
- `ztest_test_skip()` at the top of the test: the input would corrupt or hang the test
  process (an out-of-bounds write, an endless loop). The skip is removed with the fix.

```
grep -rn -B8 "^ZTEST_EXPECT_FAIL" tests/unit     # the pinned defects, with their descriptions
grep -rn -B8 "ztest_test_skip()" tests/unit
```

GUI golden images change only through `tests/unit/gui/update_goldens.py --accept NAME`,
after looking at the PNG preview it writes.

## Regression scenarios

Needs Python 3 (standard library only) and Renode 1.16 or newer: `tools/simulator/setup.sh`
downloads it, or set `$RENODE`. [reg/README.md](reg/README.md) is the full guide: options,
how a scenario is written, how references are recorded, and what to know about the
simulator.

```
python3 tests/reg/run.py                        # every scenario, our build
python3 tests/reg/run.py -k boot,hw_init,pair   # some of them
python3 tests/reg/run.py --list
python3 tests/reg/run.py -k dashboard --repeat 3            # is it stable? (random seeds 1, 2, 3)
python3 tests/reg/run.py --firmware ../reference_material/firmware/even_g1_1.66.zip   # the vendor image against its own references
python3 -m unittest tests/reg/test_proto_vectors.py         # packet builders vs tests/cases
```

The firmware defaults to `dfu_application_<version>.zip` in the repository root. On a busy
machine set `G1REG_TIMEOUT_SCALE=4` (the wall-clock limit per run). Runs are reproducible:
the simulator fixes its random seed. Under some seeds the radio link between the two
emulated lenses stalls, with the vendor image too; a run that fails on that is run again
under the next seed and the result says so (see "Random seed" in the regression guide).

A scenario is a timeline (gestures, touches, phone packets, sensor values) followed by
checks over the captured log, phone packets and display frames. The vendor recording is the
specification; where the plan or the protocol notes said something else, the scenario pins
what the vendor image does.

Scenarios that are written but not yet recorded are kept out of the discovered set (their
module's `SCENARIOS` list); [reg/progress/](reg/progress/) says for each group what is
verified, what is not, and the commands to finish it.

## Adding a command or changing behaviour

1. A vector in `tests/cases/` for the request as the app sends it, with its source.
2. Unit tests for the handler: the reply, the state, the bounds and the error paths.
3. If the change is visible on the panel, on the link or across the two lenses: a scenario,
   recorded from the vendor image when it has the behaviour, otherwise with the expected
   frames reviewed by eye.
