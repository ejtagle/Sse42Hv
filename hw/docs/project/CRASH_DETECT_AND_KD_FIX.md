# Phase 3 tooling: content-aware crash detector + KD duplicate-reply fix

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-01.  Both changes are host-side tooling (`tools\`), not driver
code, so they do not alter the `master` artifact.

## 1. The crash detector under-counted

### The defect

The reproduction campaign's automation treated "the frame hash changed" as the
crash signal and compared changes against the one known 0xD1/CI.dll reference.
A bugcheck with a *different* stop code (0xA at 839 s in a 900 s run) has a
different hash, so it was scored **no crash** and was only found by eyeballing
the last frame.  The same thing happened to the v31 arm's `v31w2` run: the
0xA/ntoskrnl.exe frame is not the reference hash.

### The fix

* `tools\crash_detect.py` - inspects frame CONTENT:
  * known BSOD raw/PNG hashes (the two byte-identical references below) are an
    immediate CRASH;
  * otherwise a **dominant blue field** (`B >= 100 and B > R+60 and B > G+30`;
    the reference screen is 98.6% BGR `#923D00`) **plus** "the last changed
    frame is at least 45 s older than the end of the run" is a CRASH (this is
    the 0xA-at-839 s case: 61 s settled);
  * light text over many rows is reported as supporting evidence;
  * **always** writes `<run>\last_frame.bin` and `last_frame.png`.
* `tools\campaign_score.py` - runs the detector over a whole campaign and
  prints verdict/confidence/blue%/settled-seconds/reason per run; exit 1 if any
  run is a CRASH.
* `bochstest\vga_cap_run.ps1` - after the capture, invokes the detector, appends
  `crash_score`/`crash_verdict` to the run meta and copies the meta into the
  evidence directory.  A detector failure can never fail the run.

### Proof (real captures, not just synthetic)

References: `symbols\kd\campaign\shell3_bsod_0xD1_CI.png`,
`symbols\kd\gb_ctl1_bsod\bsod_frame_104_668s.png` and
`symbols\kd\shell3\frame_153_823s.png` are all sha256
`EE53853C9BB2B02C52EDD6E777DC38777B989D221F014534105FB78447488622`;
the raw frame is `A0A9053212B43B4606FB78EE385105235786C83660C3F85857EBDBEBFDFED091`.

```
$ python tools\campaign_score.py --glob "symbols\kd\v31w*" --glob "symbols\kd\shell3" \
        --glob "symbols\kd\ab_a2" --glob "symbols\kd\gb_ctl1_bsod"
tag                      verdict  confidence                    blue%  settled_s reason
v31w1                    CRASH    high (known reference frame)  99%    256       known BSOD raw hash
v31w2                    CRASH    high                          99%    61        dominant blue field (98.6%); settled 61.3 s
v31w3                    CLEAN    high                          0%     1         no dominant blue field; still changing at the end
shell3                   CRASH    high (known reference frame)  99%    377       known BSOD raw hash
ab_a2                    CLEAN    high                          0%     0         no dominant blue field; still changing at the end
gb_ctl1_bsod             CRASH    high (known reference frame)  99%    -         known PNG+raw hash
6 run(s): 4 CRASH, 2 CLEAN, 0 UNKNOWN
```

* `v31w2` is the **unknown-hash** bugcheck the old detector would have scored
  clean: it is caught by content (blue 98.6%, settled 61.3 s), not by a hash.
* The same two known references via `--raw`/`--png` also report CRASH.
* Synthetic control `tmp\crash_detect_proof\`:
  * `unknown_bsod` (reference content, a pixel edited so the hash is new,
    settled 300 s) -> **CRASH** (content);
  * `clean_spinner` (last frame changed 1.1 s before the end) -> **CLEAN**;
  * `blue_but_still_changing` (blue screen, new hash, changed 1 s before the
    end) -> **CLEAN**, i.e. blue alone is not the trigger.
* Every scored run now has `last_frame.bin` (4,096,000 B) + `.png` next to its
  frames - e.g. `symbols\kd\shell3\last_frame.bin`.

## 2. KD client deadlock at the second load-symbols stop

### The defect (from `symbols\kd\gb2_kdstall\kdclient\`)

The live `kd_events.txt` shows four `STATE_CHANGE64` stops and only **three**
CONTINUEs.  At the fourth stop (383.32 s) the client reads KiBugCheckData; its
request is retried, so the target sends **two** `STATE_MANIPULATE 0x3130`
replies (392.65 s and 393.22 s), and a third at 394.41 s.  `on_packet()` treated
every non-state packet as "not a state change" and did
`self.pending_state = None` - so the duplicate reply **cancelled the queued
CONTINUE** and the target waited forever.  A second path did the same: a state
change arriving while a manipulate query was in flight was logged "deferred"
and dropped instead of being continued afterwards.

### The fix (`tools\kd_ack.py`)

* A non-state-change packet no longer clears `pending_state`.
* A `STATE_MANIPULATE` reply that nobody is waiting for is ACKed and logged
  (`duplicate STATE_MANIPULATE reply ... ignored`); it is never handed to a
  later query and never touches the stop state.
* A stop that arrives during a query is recorded and continued by `tick()` once
  the query returns, not dropped.
* `pending_state` is `(pid, is-exception, arrival, sent_at, retries)`;
  `tick()` queues **exactly one CONTINUE per stop**.  If the target has sent
  anything since the CONTINUE, no second one is ever sent (a KD target is
  stopped only while waiting for the continue); retransmission is a 1 s
  last-resort resync only while the target is completely silent, max 3.
* CONTINUE ACKs are tracked separately from FILE_IO reply ACKs and query ACKs
  (the old code reused `last_cont_id` for FILE_IO replies, so a FILE_IO ACK
  could also clear a pending CONTINUE).
* Repeated identical stops (target retransmit, same pid/kind within 5 s) are
  ignored instead of queueing a second continue.
* `Client(outdir, port, clock=time.time)` - injectable clock for the replay
  test; production behaviour is unchanged.

### Proof

`tmp\kd_replay_stall.py` replays the exact 104,072-byte recorded stream of the
stalled run:

```
accepted state changes: 4, duplicate stops: 0, duplicate replies: 2, CONTINUEs: 4
PASS replay: every stop got a continue
PASS replay: the duplicate 0x3130 replies were seen and ignored
PASS synthetic: duplicate replies do not send or cancel a continue
PASS synthetic: exactly one CONTINUE, cleared only by its ACK
ALL KD REPLAY CHECKS PASSED
```

Before the fix the same stream produced 3 CONTINUEs for 4 stops and then
silence (the live `kd_events.txt`); after it, 4/4.  The existing API self-test
`tmp\kd_ack_selftest.py` still passes all 12 checks (ReadVirtualMemory,
GetContext, KSPECIAL, page walk, bugcheck verdicts).

## Files

| file | sha256 | change |
|---|---|---|
| `tools\kd_ack.py` | `E855359C...C2B0EB` | duplicate-reply/continue fix, injectable clock |
| `tools\crash_detect.py` | `B364500C...843962C` | content-aware crash detector, last-frame save |
| `tools\campaign_score.py` | `6496C5EC...6B54BEE` | campaign-level scorer |
| `bochstest\vga_cap_run.ps1` | `667839AF...ABC0240` | appends `crash_verdict` + always scores |
| `tmp\kd_replay_stall.py` | - | replay regression test |
| `tmp\make_crash_proof.py` | - | content-detector proof cases |
