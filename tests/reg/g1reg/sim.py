"""Run one scenario in its own scratch copy of the simulator, so every run starts from fresh flash
and runs can go in parallel.
"""
import hashlib
import os
import shlex
import shutil
import signal
import subprocess
import sys
import threading
import time

from . import log as logmod
from .check import Checker, RefStore
from .frames import FrameStream
from .timeline import Timeline

HERE = os.path.dirname(os.path.abspath(__file__))
REG_DIR = os.path.dirname(HERE)
REPO = os.path.dirname(os.path.dirname(REG_DIR))
# G1REG_SIMULATOR: another simulator tree to test
SIM_SRC = os.path.abspath(os.environ.get("G1REG_SIMULATOR") or os.path.join(REPO, "tools", "simulator"))
REF_DIR = os.path.join(REG_DIR, "ref")
LENSES = ("master", "slave")

TIMEOUT_BASE_S = 120
TIMEOUT_PER_EMULATED_S = 6
TIMEOUT_SCALE = float(os.environ.get("G1REG_TIMEOUT_SCALE") or 1)
# A seed gives a reproducible radio schedule; an ESB stall retries under the next one.
AUTO_SEEDS = (1, 2, 3)
SEED = os.environ.get("G1REG_SEED")


def seeds_for(iteration, repeat):
    if repeat > 1:
        return [(int(SEED) if SEED else 1) + iteration - 1]
    return [int(SEED)] if SEED else list(AUTO_SEEDS)

_active = set()
_active_lock = threading.Lock()


def find_firmware(explicit=None):
    if explicit:
        return os.path.abspath(explicit)
    fields = {}
    try:
        with open(os.path.join(REPO, "VERSION")) as f:
            for line in f:
                key, _, value = line.partition("=")
                fields[key.strip()] = value.strip()
        name = "dfu_application_%s.%s.%s.zip" % (fields["VERSION_MAJOR"], fields["VERSION_MINOR"], fields["PATCHLEVEL"])
        candidate = os.path.join(REPO, name)
        if os.path.isfile(candidate):
            return candidate
    except (OSError, KeyError):
        pass
    candidate = os.path.join(REPO, "build", "zephyr", "dfu_application.zip")
    if os.path.isfile(candidate):
        return candidate
    raise SystemExit("g1reg: no firmware: give --firmware, or put dfu_application_<version>.zip "
                     "(from VERSION) into %s" % REPO)


def find_renode(explicit=None):
    if explicit:
        if not os.path.isfile(explicit):
            raise SystemExit("g1reg: Renode not found at %s" % explicit)
        return os.path.abspath(explicit)
    local = os.path.join(SIM_SRC, ".renode", "renode")
    if os.path.isfile(local):
        return local
    environment = os.environ.get("RENODE")
    if environment:
        if not os.path.isfile(environment):
            raise SystemExit("g1reg: $RENODE is %s, which does not exist" % environment)
        return os.path.abspath(environment)
    on_path = shutil.which("renode")
    if on_path:
        return on_path
    raise SystemExit("g1reg: Renode not found: give --renode, set $RENODE, or run tools/simulator/setup.sh")


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def copy_simulator(destination):
    def ignore(directory, names):
        skip = {".renode", ".git", "__pycache__"}
        if os.path.basename(directory) == "data":
            skip |= {"g1_extstore_left.bin", "g1_extstore_right.bin"}
        return [n for n in names if n in skip]
    shutil.copytree(SIM_SRC, destination, ignore=ignore)


def kill_all():
    with _active_lock:
        groups = list(_active)
    for group in groups:
        try:
            os.killpg(group, signal.SIGKILL)
        except ProcessLookupError:
            pass


class SimResult:
    def __init__(self, workdir, argv, returncode, timed_out, wall):
        self.workdir, self.argv, self.returncode, self.timed_out, self.wall = workdir, argv, returncode, timed_out, wall
        self.log_path = os.path.join(workdir, "log.txt")
        self.frames_dir = os.path.join(workdir, "frames")


def run_simulator(timeline, firmware, renode, workdir, frames=True, seed=None):
    simdir = os.path.join(workdir, "sim")
    copy_simulator(simdir)
    argv = [sys.executable, os.path.join(simdir, "g1sim.py"), firmware, "--renode", renode,
            "--seconds", "%g" % timeline.seconds]
    if frames:
        argv += ["--frames", os.path.join(workdir, "frames")]
    if seed is not None:
        argv += ["--execute", "emulation SetSeed %d" % seed]
    argv += timeline.g1sim_args()
    with open(os.path.join(workdir, "command.txt"), "w") as f:
        f.write(shlex.join(argv) + "\n")
    with open(os.path.join(workdir, "timeline.txt"), "w") as f:
        f.write(timeline.describe() + "\n")
    timeout = TIMEOUT_BASE_S + TIMEOUT_PER_EMULATED_S * timeline.seconds * (1.5 if timeline.uses_phone else 1.0)
    timeout *= TIMEOUT_SCALE
    tmpdir = os.path.join(workdir, "tmp")
    os.makedirs(tmpdir, exist_ok=True)
    env = dict(os.environ, TMPDIR=tmpdir)
    start = time.monotonic()
    timed_out = False
    with open(os.path.join(workdir, "log.txt"), "w") as out:
        process = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT,
                                   cwd=simdir, env=env, start_new_session=True)
        with _active_lock:
            _active.add(process.pid)
        try:
            returncode = process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            os.killpg(process.pid, signal.SIGKILL)
            returncode = process.wait()
        finally:
            with _active_lock:
                _active.discard(process.pid)
        # Renode's children share the group
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    return SimResult(workdir, argv, returncode, timed_out, time.monotonic() - start)


class Run:

    def __init__(self, scenario, timeline, result, ref, firmware):
        self.scenario, self.timeline, self.result, self.ref, self.firmware = scenario, timeline, result, ref, firmware
        self.workdir = result.workdir
        self.seconds = timeline.seconds
        self.keep_reason = None
        self.log = logmod.Log.load(result.log_path)
        self.packets = self.log.packets
        self.frames = {}
        for lens in LENSES:
            path = os.path.join(result.frames_dir, lens + ".frames")
            if os.path.isfile(path):
                self.frames[lens] = FrameStream.load(path, lens, ref)
        self.check = Checker(self)

    def query(self, name, lens):
        return self.log.query(name, lens)

    def value(self, name, lens):
        return logmod.parse_value(self.log.query(name, lens))


def run_scenario(scenario, firmware, renode, workdir, mode, firmware_sha256, seed=None):
    """mode: compare, record or update"""
    timeline = Timeline(scenario.seconds)
    scenario.build(timeline)
    ref = RefStore(os.path.join(REF_DIR, scenario.name), mode)
    if mode == "record" and ref.exists:
        return None, ["reference %s exists; use --update-ref to replace it" % ref.dir], [], []
    result = run_simulator(timeline, firmware, renode, workdir, frames=scenario.frames, seed=seed)
    run = Run(scenario, timeline, result, ref, firmware)
    problems = []
    if run.log.errors_cs:
        problems.append("a simulator model failed to compile:\n    " + "\n    ".join(run.log.errors_cs[:5]))
    if result.timed_out:
        problems.append("the simulator did not finish within %.0f s (killed); last log lines:\n%s"
                        % (result.wall, _indent(run.log.tail())))
    elif not run.log.completed or result.returncode != 0:
        problems.append("the simulator stopped early (exit %s, no 'Renode is quitting'); a monitor "
                        "command probably failed; last log lines:\n%s" % (result.returncode, _indent(run.log.tail())))
    if problems:
        run.keep_reason = "failure"
        return run, problems, [], []
    try:
        scenario.check(run)
    except Exception:
        import traceback
        run.check.fail("check() raised:\n" + traceback.format_exc().rstrip())
    failures = [str(f) for f in run.check.failures]
    changes = []
    if ref.recording and not failures:
        changes = ref.save(scenario.name, firmware, firmware_sha256)
    elif ref.recording:
        failures.append("reference NOT written because of the failures above")
    if failures:
        run.keep_reason = "failure"
    return run, failures, run.check.notes, changes


def _indent(text, prefix="    "):
    return "\n".join(prefix + line for line in text.split("\n"))
