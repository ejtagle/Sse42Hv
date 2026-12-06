"""Remove the legacy CloverEFI/ExitBootServices deferral machinery (line-based,
with per-range assertions so a shifted file fails loudly instead of corrupting).
"""
p = r'work\Sse42HvDxe\DxeMain.c'
raw = open(p, 'rb').read()
eol = b'\r\n' if b'\r\n' in raw else b'\n'
lines = raw.decode('latin1').replace('\r\n', '\n').split('\n')


def check(idx, expect):
    got = lines[idx - 1].strip()
    if expect not in got:
        raise SystemExit('line %d expected %r, got %r' % (idx, expect, got))


# (first, last_inclusive, expected marker on the first line, marker on last)
ranges = [
    # EBS trace: drop the flag from the message
    (1441, 1443, 'DEBUG ((DEBUG_INFO,', '(UINT64)(mVmxDeferred ? 1 : 0)));'),
    # the whole deferred-launch branch of the EBS callback
    (1474, 1585, 'if (mVmxDeferred) {', '}'),
    # ReadyToBoot legacy block
    (1638, 1648, 'if (!mCloverEfi && mVmxDeferred) {', '}'),
    # entry-time decision
    (1919, 1924, 'mCloverEfi  = Sse42HvDetectCloverEfi ();', '#endif'),
    # entry-time stash
    (2207, 2213, 'ExitBtEvent = NULL;', '}'),
    # entry-time early return
    (2270, 2275, 'if (mVmxDeferred) {', '}'),
    # declarations
    (1357, 1358, 'STATIC BOOLEAN                mVmxDeferred = FALSE;', 'mCloverEfi'),
]
# the detection routine: comment block through the closing brace
ranges.append((1360, 1415, '//', '}'))

ranges.sort(key=lambda r: r[0], reverse=True)
for first, last, m_first, m_last in ranges:
    check(first, m_first)
    check(last, m_last)

replace_with = {
    1441: ['  DEBUG ((DEBUG_INFO, "[Sse42Hv] ExitBootServices callback FIRED\\n"));'],
    1919: [],
    2270: [],
    1357: [],
    1360: [],
    2207: ['  ExitBtEvent = NULL;'],
    1638: [],
    1474: [],
}

for first, last, _, _ in ranges:
    repl = replace_with.get(first, [])
    lines[first - 1:last] = repl

# unguard the VmxInitialize call
for i, l in enumerate(lines):
    if l.strip() == 'if (!mVmxDeferred) {':
        lines[i] = ('  //\n'
                    '  // VMX is always armed at driver entry: the real-mode BIOS thunks that\n'
                    '  // used to force an ExitBootServices deferral run as VM86 guests.\n'
                    '  //\n'
                    '  {')
        print('unguarded VmxInitialize at line', i + 1)

out = '\n'.join(lines).replace('\n', eol.decode('latin1'))
open(p, 'wb').write(out.encode('latin1'))

left = out.count('mVmxDeferred') + out.count('mCloverEfi')
print('remaining deferral references:', left)
for i, l in enumerate(out.replace('\r\n', '\n').split('\n')):
    if 'mVmxDeferred' in l or 'mCloverEfi' in l:
        print('  %d: %s' % (i + 1, l.strip()[:100]))
