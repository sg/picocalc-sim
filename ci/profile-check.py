#!/usr/bin/env python3
"""Checks the profile a script wrote of tests/profile with `debug profile write` and `debug profile
folded`, taken with callers from the start until core 0 reached finished().

  ci/profile-check.py BOARD REPORT FOLDED

The firmware spends known shares of its time in each function, which the samples must show: prints
a line for each check and exits nonzero if any fails.
"""
import re
import sys

board, report_path, folded_path = sys.argv[1:4]
failed = False


def check(ok, text):
    global failed
    print("%s %s: %s" % ("ok  " if ok else "FAIL", board, text))
    failed |= not ok


# Each core's summary, its functions as name -> (self, with calls), and its instructions' shares.
asleep, functions, instructions, text = {}, {0: {}, 1: {}}, {0: {}, 1: {}}, {}
core, table = None, None
for line in open(report_path, errors="replace"):
    line = line.rstrip()
    m = re.match(r"Core (\d): [0-9.]+ s sampled: ([0-9.]+)% running code, ([0-9.]+)% asleep", line)
    if m:
        core, table = int(m.group(1)), functions
        asleep[core] = float(m.group(3))
        continue
    m = re.match(r"Core (\d): the instructions", line)
    if m:
        core, table = int(m.group(1)), instructions
        continue
    m = re.match(r" +([0-9.]+)% +([0-9.]+)% +[0-9.]+  (\S+)$", line)
    if m and table is functions:
        functions[core][m.group(3)] = (float(m.group(1)), float(m.group(2)))
        continue
    m = re.match(r" +([0-9.]+)%  [0-9a-f]{8}  (.*?) +\((\S+)\)$", line)
    if m and table is instructions:
        instructions[core][m.group(3)] = float(m.group(1))
        text[m.group(3)] = m.group(2)

folded = {}
for line in open(folded_path, errors="replace"):
    stack, _, count = line.rstrip().rpartition(" ")
    folded[stack] = folded.get(stack, 0) + int(count)


def own(name, core=0):
    return functions[core].get(name, (0.0, 0.0))[0]


def with_calls(name, core=0):
    return functions[core].get(name, (0.0, 0.0))[1]


def at(name):
    return instructions[0].get(name, 0.0)


light, heavy = own("spin_light"), own("spin_heavy")
check(light > 0 and 2.8 <= heavy / light <= 3.2,
      "heavy() spins three times as long as light(): %.2f%% and %.2f%% of core 0's time" % (heavy, light))
check(abs(with_calls("heavy") - heavy) <= 0.15 and abs(with_calls("light") - light) <= 0.15 and own("heavy") < 0.1 and
      abs(with_calls("spin_heavy") - heavy) <= 0.01,
      "with what they call, heavy() has %.2f%% and light() %.2f%%, heavy() %.2f%% in itself, and spin_heavy(), "
      "which calls nothing, %.2f%%" % (with_calls("heavy"), with_calls("light"), own("heavy"), with_calls("spin_heavy")))
nested = "core0;main;" + "deep;" * 6 + "spin_deep"
check(own("spin_deep") > 5 and abs(with_calls("deep") - own("spin_deep")) <= 0.15 and folded.get(nested, 0) > 0,
      "deep(), six calls of it inside one another, counts its time once: %.2f%% with spin_deep()'s %.2f%%"
      % (with_calls("deep"), own("spin_deep")))
tick = own("spin_tick")
check(4.2 <= tick <= 6.0,
      "the interrupt handler that runs for a twentieth of each millisecond has %.2f%% of the time" % tick)
handler = [s for s in folded if re.match(r"core0;([^;]+;)*tick;spin_tick$", s)]
under_main = [s for s in folded if "spin_tick" in s and ";main;" in s + ";"]
check(handler and not under_main and with_calls("main") >= 85 and with_calls("main") + tick < 100.5,
      "the handler's time is its own, not main()'s, which has %.2f%% with what it calls: %s"
      % (with_calls("main"), ", ".join(handler[:2]) or "no handler found"))
subs, bne = at("spin_heavy"), at("spin_heavy+0x2")
check(subs > 0 and 1.7 <= bne / subs <= 2.3,
      "the loop's branch takes two clock cycles to its subtraction's one: %.2f%% and %.2f%%" % (bne, subs))
ldr, add = at("timed+0x2"), at("timed+0x4")
check(add > 0 and 1.6 <= ldr / add <= 2.4,
      "timed()'s load takes two clock cycles to the one of the add after it: %.2f%% and %.2f%%" % (ldr, add))
slept = max((n for n in instructions[0] if n.startswith("sleep_until")), key=at, default="")
check(18 <= asleep.get(0, 0) <= 30 and abs(own("sleep_until") - asleep[0]) <= 0.5 and
      text.get(slept, "").split(" ")[0] in ("wfe", "wfi"),
      "core 0 is asleep for %.1f%% of the time, which is counted where it sleeps: sleep_until() has %.2f%%, at its %s"
      % (asleep.get(0, 0), own("sleep_until"), text.get(slept, "?")))
# Most samples in hops() and hop() fall on a call or a return, where the callers change.
hopping = sorted(s for s in folded if s.startswith("core0;") and re.search(r";hops?(;|$)", s))
check(hopping == ["core0;main;hops", "core0;main;hops;hop"] and folded[hopping[1]] > 50,
      "samples at calls and returns have the callers as they were when the instruction started: " + ", ".join(hopping))
forever = "core1_main;no_return;spin_forever"
ended = [s for s in folded if s.startswith("core1;") and s.endswith(forever)]
check(own("spin_forever", 1) >= 90 and with_calls("no_return", 1) >= 90 and with_calls("core1_main", 1) >= 95 and
      ended and not any("after_no_return" in s for s in folded) and "after_no_return" not in functions[1],
      "core 1 spends %.2f%% of its time in spin_forever(), whose caller is no_return(), which ends with the call, "
      "and not the function after it: %s" % (own("spin_forever", 1), ", ".join(ended) or "not found"))
sys.exit(1 if failed else 0)
