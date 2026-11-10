#!/usr/bin/env python3
"""Run the regression scenarios on the Renode simulator."""
import argparse
import concurrent.futures
import fnmatch
import importlib.util
import os
import shutil
import sys
import tempfile
import time
import xml.etree.ElementTree as ET

REG_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, REG_DIR)
sys.dont_write_bytecode = True          # no __pycache__

from g1reg import Scenario, sim  # noqa: E402

SCENARIO_DIR = os.path.join(REG_DIR, "scenarios")


def discover():
    """Module-level Scenario instances and SCENARIOS list entries."""
    found, names = [], {}
    for filename in sorted(os.listdir(SCENARIO_DIR)):
        if not (filename.startswith("test_") and filename.endswith(".py")):
            continue
        module_name = "scenarios." + filename[:-3]
        spec = importlib.util.spec_from_file_location(module_name, os.path.join(SCENARIO_DIR, filename))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        candidates = [v for v in vars(module).values() if isinstance(v, Scenario)]
        candidates += [v for v in getattr(module, "SCENARIOS", []) if isinstance(v, Scenario)]
        seen = set()
        for scenario in candidates:
            if id(scenario) in seen:
                continue
            seen.add(id(scenario))
            if scenario.name in names:
                raise SystemExit("g1reg: scenario name %r is used in %s and %s"
                                 % (scenario.name, names[scenario.name], filename))
            names[scenario.name] = filename
            found.append((module_name, scenario))
    return found


def select(scenarios, patterns):
    if not patterns:
        return scenarios
    wanted = [p for arg in patterns for p in arg.split(",") if p]
    return [(m, s) for m, s in scenarios
            if any(p in s.name or fnmatch.fnmatchcase(s.name, p) for p in wanted)]


class Outcome:
    def __init__(self, module, scenario, iteration, failures, notes, changes, wall, kept, seed, stalled_seeds):
        self.module, self.scenario, self.iteration = module, scenario, iteration
        self.failures, self.notes, self.changes, self.wall, self.kept = failures, notes, changes, wall, kept
        self.seed, self.stalled_seeds = seed, stalled_seeds

    @property
    def passed(self):
        return not self.failures


def execute(module, scenario, iteration, args, firmware, renode, sha256, mode):
    """Retries under the next seed when the ESB link stalls."""
    seeds = sim.seeds_for(iteration, args.repeat)
    stalled_seeds = []
    start = time.monotonic()
    for seed in seeds:
        workdir = tempfile.mkdtemp(prefix="g1reg-%s-" % scenario.name)
        try:
            run, failures, notes, changes = sim.run_scenario(scenario, firmware, renode, workdir, mode, sha256, seed)
        except Exception:
            import traceback
            run, failures, notes, changes = None, ["harness error:\n" + traceback.format_exc().rstrip()], [], []
        kept = None
        if args.keep:
            kept = workdir
        elif failures:
            shutil.rmtree(os.path.join(workdir, "sim"), ignore_errors=True)
            kept = workdir
        else:
            shutil.rmtree(workdir, ignore_errors=True)
        if not (run is not None and run.check.esb_stalled):
            break
        stalled_seeds.append(seed)
        if seed != seeds[-1] and not args.keep:
            shutil.rmtree(workdir, ignore_errors=True)
    wall = time.monotonic() - start
    return Outcome(module, scenario, iteration, failures, notes, changes, wall, kept, seed, stalled_seeds)


def seed_text(outcome):
    stalled = ", ".join(str(s) for s in outcome.stalled_seeds)
    if outcome.stalled_seeds and outcome.stalled_seeds[-1] == outcome.seed:
        return "ESB link stalled under seed %s" % stalled
    if outcome.stalled_seeds:
        return "seed %d (ESB link stalled under seed %s)" % (outcome.seed, stalled)
    return "seed %d" % outcome.seed if outcome.seed != sim.AUTO_SEEDS[0] else ""


def report(outcome, repeat, verbose):
    label = outcome.scenario.name + (" #%d" % outcome.iteration if repeat > 1 else "")
    status = "PASS" if outcome.passed else "FAIL"
    line = "%s  %-24s %6.1f s" % (status, label, outcome.wall)
    if seed_text(outcome):
        line += "   " + seed_text(outcome)
    if outcome.kept:
        line += "   scratch: " + outcome.kept
    print(line, flush=True)
    for failure in outcome.failures:
        print("      " + failure.replace("\n", "\n      "))
    if verbose or not outcome.passed:
        for note in outcome.notes:
            print("      note: " + note)
    for change in outcome.changes:
        print("      ref: " + change)


def write_junit(path, outcomes, total_wall):
    suite = ET.Element("testsuite", name="g1reg", tests=str(len(outcomes)),
                       failures=str(sum(1 for o in outcomes if not o.passed)), errors="0",
                       time="%.1f" % total_wall)
    for o in outcomes:
        case = ET.SubElement(suite, "testcase", classname="tests.reg." + o.module,
                             name=o.scenario.name + ("[%d]" % o.iteration if o.iteration > 1 else ""),
                             time="%.1f" % o.wall)
        if not o.passed:
            failure = ET.SubElement(case, "failure", message=o.failures[0].split("\n")[0][:200])
            failure.text = "\n".join(o.failures)
        if o.notes or o.kept or seed_text(o):
            out = ET.SubElement(case, "system-out")
            out.text = "\n".join(([seed_text(o)] if seed_text(o) else []) + ["note: " + n for n in o.notes]
                                 + (["scratch: " + o.kept] if o.kept else []))
    ET.ElementTree(suite).write(path, encoding="utf-8", xml_declaration=True)


def main():
    parser = argparse.ArgumentParser(description="Run the even_g1_fw regression scenarios on the simulator.")
    parser.add_argument("-k", action="append", metavar="PATTERN",
                        help="only scenarios whose name contains PATTERN (or matches it as a glob); "
                             "comma-separated or repeated")
    parser.add_argument("-j", type=int, default=2, metavar="N", help="simulators to run at once (default 2)")
    parser.add_argument("--firmware", metavar="ZIP", help="firmware update zip (default: from VERSION)")
    parser.add_argument("--renode", metavar="PATH", help="Renode executable")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--record-ref", action="store_true",
                       help="write ref/<scenario>/ from this run (use the vendor image); "
                            "refuses to replace an existing reference")
    group.add_argument("--update-ref", action="store_true",
                       help="as --record-ref, replacing existing references; prints what changed")
    parser.add_argument("--keep", action="store_true", help="keep every scratch directory")
    parser.add_argument("--repeat", type=int, default=1, metavar="N",
                        help="run each scenario N times, under random seeds 1..N (N radio schedules)")
    parser.add_argument("--junit", metavar="OUT.xml", help="also write a JUnit XML report")
    parser.add_argument("--list", action="store_true", help="list the scenarios and exit")
    parser.add_argument("-v", "--verbose", action="store_true", help="print notes of passed runs too")
    args = parser.parse_args()

    scenarios = select(discover(), args.k)
    if args.list:
        for module, scenario in scenarios:
            print("%-24s %6g s  %s  %s" % (scenario.name, scenario.seconds, module, scenario.description))
        return 0
    if not scenarios:
        print("g1reg: no scenario selected", file=sys.stderr)
        return 1
    mode = "record" if args.record_ref else "update" if args.update_ref else "compare"
    if mode != "compare" and args.repeat > 1:
        parser.error("--repeat cannot be combined with --record-ref / --update-ref")

    firmware = sim.find_firmware(args.firmware)
    renode = sim.find_renode(args.renode)
    sha256 = sim.sha256_of(firmware)
    print("g1reg: firmware %s (sha256 %s)" % (firmware, sha256[:16]))
    print("g1reg: renode %s; %d scenario(s) x %d, -j %d, %s"
          % (renode, len(scenarios), args.repeat, args.j,
             {"compare": "comparing with ref/", "record": "recording ref/", "update": "updating ref/"}[mode]),
          flush=True)

    jobs = [(m, s, i) for i in range(1, args.repeat + 1) for m, s in scenarios]
    outcomes = []
    start = time.monotonic()
    pool = concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.j))
    try:
        futures = [pool.submit(execute, m, s, i, args, firmware, renode, sha256, mode) for m, s, i in jobs]
        for future in concurrent.futures.as_completed(futures):
            outcome = future.result()
            outcomes.append(outcome)
            report(outcome, args.repeat, args.verbose)
    except KeyboardInterrupt:
        print("g1reg: interrupted, stopping the simulators", file=sys.stderr)
        pool.shutdown(wait=False, cancel_futures=True)
        sim.kill_all()
        return 1
    pool.shutdown()
    total = time.monotonic() - start

    outcomes.sort(key=lambda o: ([s for _, s in scenarios].index(o.scenario), o.iteration))
    failed = [o for o in outcomes if not o.passed]
    if args.repeat > 1:
        for module, scenario in scenarios:
            mine = [o for o in outcomes if o.scenario is scenario]
            walls = [o.wall for o in mine]
            stalls = sum(1 for o in mine if o.stalled_seeds)
            print("g1reg: %-24s %d/%d passed%s, wall %.0f..%.0f s"
                  % (scenario.name, sum(o.passed for o in mine), len(mine),
                     " (%d ESB link stall%s)" % (stalls, "" if stalls == 1 else "s") if stalls else "",
                     min(walls), max(walls)))
    stepped = [o for o in outcomes if o.passed and o.stalled_seeds]
    if stepped:
        print("g1reg: %d scenario(s) passed under a later seed after an ESB link stall: %s"
              % (len(stepped), ", ".join(o.scenario.name for o in stepped)))
    print("g1reg: %d passed, %d failed in %.0f s" % (len(outcomes) - len(failed), len(failed), total))
    if args.junit:
        write_junit(args.junit, outcomes, total)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
