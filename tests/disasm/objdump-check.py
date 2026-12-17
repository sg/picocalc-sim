#!/usr/bin/env python3
# Checks emu/disasm.c against GNU objdump on every set ci/disasm-test.sh digests, then with --update
# rewrites digests.txt and cases.txt from the output it checked. Run it after changing the
# disassembler, with an objdump that knows Arm (binutils-multiarch or arm-none-eabi-objdump):
#   tests/disasm/objdump-check.py OBJDUMP DISASM_DUMP [--update]
# Build DISASM_DUMP with: cc -O2 -Iemu tests/disasm/disasm-dump.c emu/disasm.c -o disasm-dump
import collections, hashlib, os, re, struct, subprocess, sys, tempfile

here = os.path.dirname(os.path.abspath(__file__))
root = os.path.dirname(os.path.dirname(here))
SETS = [
    ('v8m-all16', 'v8m', ['--gen', 'all16']),
    ('v6m-all16', 'v6m', ['--v6m', '--gen', 'all16']),
    ('v8m-random32', 'v8m', ['--gen', 'random32']),
    ('v6m-random32', 'v6m', ['--v6m', '--gen', 'random32']),
    ('v8m-it', 'v8m', ['--gen', 'it']),
    ('v8m-rom-a2', 'v8m', [os.path.join(root, 'roms/rp2350/A2/bootrom-combined.bin')]),
    ('v8m-rom-a4', 'v8m', [os.path.join(root, 'roms/rp2350/A4/bootrom-combined.bin')]),
]
line_re = re.compile(r'^\s*([0-9a-f]+):\t([0-9a-f]{4}(?: [0-9a-f]{4})?)\s*\t(.*)$')

# Instructions objdump decodes that the Cortex-M33 or Cortex-M0+ lacks: Advanced SIMD, MVE, Armv8.1-M
# loops and pointer authentication, Armv8-A additions, and A-profile system instructions.
OUTSIDE = re.compile(
    r'^(srs|rfe|cps|hvc|smc|vdup|clrm|pacg|pac|aut|autg|bti|bxaut|stlexd|ldaexd|ldrexd|str\?\?|ldr\?\?|'
    r'vmov\.[su]?(8|16)\b|vld[1-4]|vst[1-4]|bf|bfl|bfx|bflx|bfcsel|wls|dls|le|lctp|letp|wlstp|dlstp|crc32|hlt|'
    r'setpan|setend|sha|aes|vdot|vmmla|vusdot|vsdot|vudot|vummla|vsmmla|csel|csinc|csinv|csneg|cinc|cset|'
    r'csetm|cinv|cneg|lsll|lsrl|asrl|sqrshr|uqrshl|sqshl|uqshl|srshr|urshr|vcx|cx[1-3]|vjcvt|esb|csdb|'
    r'pssbb|ssbb|sb\b)')
OUTSIDE_V6M = re.compile(r'^(cbz|cbnz|it[te]*$|bxns|blxns)')
V6M_32BIT = ('bl', 'msr', 'mrs', 'dsb', 'dmb', 'isb', 'udf')


def objdump_run(objdump, mach, path):
    p = subprocess.run([objdump, '-D', '-b', 'binary', '-m', mach, '-M', 'force-thumb,reg-names-std', path],
                       capture_output=True, text=True, check=True)
    res = {}
    for ln in p.stdout.splitlines():
        m = line_re.match(ln)
        if m:
            res[int(m.group(1), 16)] = (m.group(2), m.group(3))
    return res


def reference(objdump, arch, path):
    data = open(path, 'rb').read()
    main = objdump_run(objdump, 'armv8-m.main' if arch == 'v8m' else 'armv6s-m', path)
    # objdump names some coprocessors after old Arm extensions, so coprocessor instructions for any
    # but the FPU's are decoded again as coprocessor 7, which it writes generically.
    cp = {}
    generic = {}
    if arch == 'v8m':
        blob = bytearray(data)
        for addr, (raw, text) in main.items():
            hws = [int(h, 16) for h in raw.split()]
            if len(hws) == 2 and (hws[0] & 0xec00) == 0xec00 and ((hws[1] >> 8) & 0xe) != 0xa:
                cp[addr] = (hws[1] >> 8) & 15
                struct.pack_into('<H', blob, addr + 2, (hws[1] & 0xf0ff) | 0x0700)
        with tempfile.NamedTemporaryFile(delete=False) as t:
            t.write(blob)
        generic = objdump_run(objdump, 'armv7', t.name)
        os.unlink(t.name)
    ref = {}
    for addr, (raw, text) in main.items():
        undef = '@ <UNDEFINED> instruction: 0x%s' % raw.replace(' ', '')
        hws = [int(h, 16) for h in raw.split()]
        if addr in cp:
            op1 = (hws[0] >> 4) & 0x3f
            if (op1 & 0x30) == 0x30 or (op1 & 0x3e) == 0 or ((op1 & 0x3a) == 0 and (op1 & 0x3e) != 4):
                text = undef
            else:
                text = re.sub(r'^(\S+\t)7, ', lambda m: '%s%d, ' % (m.group(1), cp[addr]), generic[addr][1])
                text = re.sub(r'@ <UNDEFINED> instruction: 0x\S+', undef, text)
        text = re.sub(r'\t@ <UNPREDICTABLE>$', '', text)
        text = re.sub(r'\t@ unpredictable.*$', '', text)
        text = re.sub(r'^\t+', '', text)
        text = re.sub(r'\t+@', '\t@', text)
        # Advanced SIMD data processing sits in coprocessor space the M-profile leaves undefined.
        if len(hws) == 2 and (hws[0] & 0xef00) == 0xef00:
            text = undef
        ref[addr] = (raw, text)
    return ref


def nocond(m):
    return re.sub(r'(eq|ne|cs|cc|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al|<und>)(?=\.|$)', '', m, count=1)


def accepted(arch, raw, rtext, otext, recent_it):
    """The reason objdump's text may differ from the disassembler's, or None."""
    mnem = rtext.split('\t')[0]
    undef = otext.startswith('@ <UNDEFINED>')
    if arch == 'v6m':
        if recent_it > 0 and not re.match(r'^it[te]*$', mnem):
            return 'in an IT block the Cortex-M0+ lacks'
        if re.sub(r'\t(dmb|dsb)\tun(st)?$', lambda m: '\t%s\tnsh%s' % (m.group(1), m.group(2) or ''),
                  '\t' + rtext)[1:] == otext:
            return 'old barrier option name'
        if len(raw) > 4 and undef and nocond(mnem).split('.')[0] not in V6M_32BIT:
            return 'not in Armv6-M'
        if undef and OUTSIDE_V6M.match(mnem):
            return 'not in Armv6-M'
    if undef and ('<undefined>' in rtext or '(UNDEF' in rtext or '<unknown>' in rtext or '<impl def' in rtext
                  or mnem.startswith('undefined')):
        return 'undefined to objdump too'
    if undef and len(raw) > 4 and nocond(mnem) in ('blx', 'strexd', 'ldrexd'):
        return 'not in Armv8-M'
    if undef and re.match(r'^(str|strb|strh)t?\S*\t[^,]+, \[pc', rtext):
        return 'store relative to the pc'
    if undef and re.match(r'^(stc|ldc|mcr|mrc|mcrr|mrrc|cdp)2?l?\S*\t1[01], ', rtext):
        return 'coprocessor instruction for the FPU'
    if undef and re.match(r'^(msr|mrs)\S*\t', rtext) and re.search(r'_(abt|usr|svc|irq|fiq|und|mon|hyp)|SPSR|ELR',
                                                                   rtext):
        return 'A-profile banked register'
    m = re.match(r'^(vldm|vstm|fldm|fstm|vpush|vpop)\S*\t.*\{([sd])(\d+)-[sd]?(\d+)\}', otext)
    if m and (int(m.group(4)) > 31 or int(m.group(4)) - int(m.group(3)) >= 16):
        return 'register list past the last register'
    if 'overflow reg' in rtext or 'illegal' in rtext:
        return 'register list past the last register'
    if re.match(r'^msr\S*\tCPSR_', rtext) and re.match(r'^msr\S*\tAPSR', otext):
        return 'APSR, which objdump calls CPSR'
    if re.match(r'^ld\w*t\t[^,]+, \[pc', nocond(mnem) + '\t' + rtext.split('\t', 1)[-1]):
        return 'unprivileged load from the pc, which is a literal load'
    if undef and (OUTSIDE.match(mnem) or OUTSIDE.match(nocond(mnem))):
        return 'not in Armv8-M Mainline'
    return None


def check(objdump, dump, name, arch, args):
    with tempfile.TemporaryDirectory() as tmp:
        stream = args[-1]
        if '--gen' in args:
            stream = os.path.join(tmp, 'stream.bin')
            args = args + ['--emit', stream]
        out = subprocess.run([dump] + args, capture_output=True, text=True, check=True).stdout
        ref = reference(objdump, arch, stream)
    ours = {}
    for ln in out.splitlines():
        a, raw, text = ln.split('\t', 2)
        ours[int(a, 16)] = (raw, text)
    bad = collections.Counter()
    shown = 0
    recent_it = 0
    verified = []
    for addr in sorted(ref):
        raw, rtext = ref[addr]
        mnem = rtext.split('\t')[0]
        if re.match(r'^it[te]*$', mnem):
            recent_it = 5
        else:
            recent_it -= 1
        oraw, otext = ours.get(addr, (None, None))
        if oraw == raw and otext == rtext:
            if recent_it <= 0:
                verified.append((addr, raw, otext))
            continue
        if oraw == raw and accepted(arch, raw, rtext, otext, recent_it):
            continue
        bad[mnem.split('.')[0]] += 1
        if shown < 30 and bad[mnem.split('.')[0]] <= 3:
            print('  %x %s\n    objdump %s\n    ours    %s' % (addr, raw, rtext, otext))
            shown += 1
    print('%s: %d instructions, %d differ%s' % (name, len(ref), sum(bad.values()),
                                               ' ' + str(dict(bad.most_common(10))) if bad else ''))
    return sum(bad.values()) == 0, out, verified


def shape(text):
    s = re.sub(r'\{[^}]*\}', '{L}', text)
    s = re.sub(r'0x[0-9a-f]+', 'X', s)
    s = re.sub(r'\b(r\d+|sp|lr|pc|s\d+|d\d+|cr\d+)\b', 'R', s)
    return re.sub(r'\d+', 'N', s)


def main():
    if len(sys.argv) < 3:
        sys.exit('usage: objdump-check.py OBJDUMP DISASM_DUMP [--update]')
    objdump, dump = sys.argv[1], sys.argv[2]
    ok = True
    digests = []
    cases = {}
    for name, arch, args in SETS:
        good, out, verified = check(objdump, dump, name, arch, args)
        ok = ok and good
        digests.append('%s  %s' % (hashlib.sha256(out.encode()).hexdigest(), name))
        if name.endswith('-it'):
            continue
        for addr, raw, text in verified:
            if text.startswith('@ <UNDEFINED>'):
                hw1 = int(raw.split()[0], 16)
                key = (arch, 'undefined', hw1 >> (8 if len(raw) > 4 else 10))
            else:
                key = (arch, shape(text))
            cases.setdefault(key, '%s\t%x\t%s\t%s' % (arch, addr, raw, text))
    if not ok:
        sys.exit('differences found; digests and cases left unchanged')
    if '--update' in sys.argv:
        with open(os.path.join(here, 'digests.txt'), 'w') as f:
            f.write('\n'.join(digests) + '\n')
        with open(os.path.join(here, 'cases.txt'), 'w') as f:
            f.write('\n'.join(sorted(cases.values(), key=lambda c: (c.split('\t')[0], c.split('\t')[2]))) + '\n')
        print('wrote digests.txt and %d cases' % len(cases))


main()
