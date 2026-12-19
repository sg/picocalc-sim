#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "chip.h"

// A profiler that records which instruction each core is running at moments spread a little
// unevenly over emulated time, so that they do not keep step with the firmware's timers, for the
// machine's thread and for callers that hold the machine's lock.

// Set while samples are being taken, for the machine to run the cores through profile_run.
extern bool profile_on;
// Runs the core as cpu_run(c, target) does, to the same state, recording the instruction that is
// running at each moment a sample falls due and, if they were asked for, the calls that led to it.
void profile_run(cpu_t *c, uint64_t target);
// Takes the samples that fall in the time from c->t to `to`, which the core spends running nothing:
// asleep at a WFI or WFE, which is then the instruction recorded, or else held in reset, stalled or
// locked up.
void profile_idle(cpu_t *c, uint64_t to, bool asleep);
// Carries out a profile command given as its words after "profile" (start [calls] [every
// <microseconds>], stop, clear, a number of functions to list or nothing, write <file>, folded
// <file>), with file the rest of the line from the second word on, and returns false with the
// reason in out, or true with what was done or the report in it.
bool profile_command(int n, char **word, const char *file, char *out, size_t len);
