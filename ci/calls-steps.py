#!/usr/bin/env python3
"""Checks the call stacks a script logged with `debug backtrace` after each `debug step`.

  ci/calls-steps.py LOG [FUNCTION...]

One instruction can only leave the callers as they were, add the instruction after it as a caller
when it is a call, add the instruction an exception interrupted, or take the innermost caller away
when it returns. Anything else means the callers were found wrongly before or after the step. Fails
on such a step, and on a caller that was only guessed at from the stack unless the core is in one of
the FUNCTIONs. A line with SEGMENT in it starts a new run of steps.
"""
import re
import sys

FRAME = re.compile(r"#(\d+)\s+([0-9a-f]{8})(?:  (\S+))?(.*)$")


def read(path):
    segments, stack = [[]], None
    for line in open(path, errors="replace"):
        line = line.rstrip()
        if "SEGMENT" in line:
            segments.append([])
            continue
        m = FRAME.search(line)
        if not m:
            continue
        name, note = m.group(3) or "", m.group(4)
        # A frame with no name has its note where the name would be.
        if name.startswith("("):
            name, note = "", name + note
        if m.group(1) == "0":
            stack = []
            segments[-1].append(stack)
        stack.append((int(m.group(2), 16), name, "found on the stack" in note, "interrupted" in note))
    return [s for s in segments if s]


def show(stack):
    return " <- ".join("%08x %s%s" % (pc, name, "?" if guess else "") for pc, name, guess, _ in stack)


def main():
    allowed = sys.argv[2:]
    seen = {"steps": 0, "calls": 0, "returns": 0, "exceptions": 0}
    bad = 0
    for stacks in read(sys.argv[1]):
        for before, after in zip(stacks, stacks[1:]):
            seen["steps"] += 1
            guessed = [s for s in (before, after) if any(f[2] for f in s)]
            if guessed:
                where = guessed[0][0][1].split("+")[0]
                if where not in allowed:
                    bad += 1
                    print("guessed callers in %s:\n  %s" % (where or "code with no name", show(guessed[0])))
                continue
            b, a = [f[0] for f in before], [f[0] for f in after]
            if a[1:] == b[1:]:
                continue
            if len(a) == len(b) + 1 and a[2:] == b[1:] and a[1] - b[0] in (2, 4):
                seen["calls"] += 1
            elif len(a) == len(b) + 1 and a[2:] == b[1:] and after[1][3]:
                seen["exceptions"] += 1
            elif a == b[1:]:
                seen["returns"] += 1
            else:
                bad += 1
                print("the callers changed in one step:\n  %s\n  %s" % (show(before), show(after)))
            if bad > 8:
                break
    print(", ".join("%d %s" % (n, what) for what, n in seen.items()))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
