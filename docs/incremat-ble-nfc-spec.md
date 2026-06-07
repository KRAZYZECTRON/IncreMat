# IncreMat — BLE / NFC Integration Spec (firmware side)

Authoritative as of the current `src/main.cpp`. Every layout below was read from the
firmware, not inferred. Where the firmware is missing something your app needs, it is
called out as a **GAP** with a proposed fix.

All multi-byte integers in payloads are **little-endian** unless stated otherwise.
Default ATT MTU (23 → 20 usable bytes) is sufficient: the largest payload is 14 bytes,
so no MTU negotiation is required.

---

## 0. UID byte order — CONFIRMED, no reversal needed

- The PN532 returns the card's NFCID1 in **transmission order** (the order the bytes
  come off the card, MSB-first as printed on most tools).
- Android `Tag.getId()` / `nfc_manager` for ISO-14443A (NfcA) returns the UID in the
  **same** transmission order.
- Therefore the firmware and your app see the **identical byte sequence, same order**.
  Normalizing both with "lowercase hex, 2-char zero-padded per byte, concatenated, no
  separators" yields the same Firestore doc ID.
- Example: card transmits `04 A2 0B C4` → firmware sends bytes `04 A2 0B C4` → your
  normalizer produces `"04a20bc4"`. **Match. Do not reverse.**
- One-time sanity check recommended: enroll one known card, confirm the `NFC_SCAN`
  bytes (below) equal `Tag.getId()` byte-for-byte.

---

## 1. BLE service + device name — CONFIRMED

- **Device name (advertised): `IncreMat`** — exact string, not a prefix. (Firmware
  `BLE_DEVICE_NAME = "IncreMat"`.) The service UUID is also in the advertisement, and
  scan-response is enabled. Filtering by service UUID is the robust path; the name is
  exactly `IncreMat` if you filter by name.
- **Service UUID: `4fafc201-1fb5-459e-8fcc-c5c9c3319100`** — all NFC characteristics
  live on this one service (same service as reps/speed/battery/etc.).

---

## 2. Characteristic table

| Name          | UUID                                   | Properties            | Direction      | Payload (summary) |
|---------------|----------------------------------------|-----------------------|----------------|-------------------|
| REP_COUNT     | `4fafc201-…-c5c9c3319101`              | NOTIFY                | mat → app      | uint16 LE cumulative reps |
| REP_SPEED     | `4fafc201-…-c5c9c3319102`              | NOTIFY                | mat → app      | float32 LE avg sec/rep |
| BATTERY       | `4fafc201-…-c5c9c3319103`              | NOTIFY                | mat → app      | uint8 percent |
| MAT_PLACED    | `4fafc201-…-c5c9c3319104`              | NOTIFY                | mat → app      | uint8 (1 = placed) |
| MUSIC_TRACK   | `4fafc201-…-c5c9c3319105`              | WRITE_NR              | app → mat      | (audio, out of scope here) |
| PLAYBACK      | `4fafc201-…-c5c9c3319106`              | NOTIFY                | mat → app      | `[layer:u8][chunk:u8]` |
| **NFC_SCAN**    | `4fafc201-…-c5c9c3319107`            | **NOTIFY**            | mat → app      | `[uidLen:u8][uid: uidLen bytes]` |
| **NFC_ROSTER**  | `4fafc201-…-c5c9c3319108`            | **WRITE**             | app → mat      | command frames (see §4) |
| **NFC_OFFLINE** | `4fafc201-…-c5c9c3319109`            | **NOTIFY + WRITE**    | both           | app writes commands; mat notifies session records (see §5) |

Full UUIDs for the NFC three:
- NFC_SCAN  : `4fafc201-1fb5-459e-8fcc-c5c9c3319107`
- NFC_ROSTER: `4fafc201-1fb5-459e-8fcc-c5c9c3319108`
- NFC_OFFLINE: `4fafc201-1fb5-459e-8fcc-c5c9c3319109`

NFC_SCAN and NFC_OFFLINE each have a CCCD (0x2902) descriptor — enable notifications on
both. NFC_ROSTER is write-with-response (WRITE, not WRITE_NR).

Firmware-wide caps:
- `NFC_UID_MAXLEN = 7` (4- and 7-byte UIDs supported; 7 is the max accepted).
- `NFC_MAX_KNOWN = 32` (roster size).
- `NFC_MAX_BUFFERED = 32` (offline sessions).

---

## 3. NFC_SCAN — tap → app (NOTIFY)

**Sent only when BLE is connected ("online").** Offline taps are NOT notified (no link).

Payload = **raw bytes, not ASCII**:

```
offset 0      : uidLen  (uint8, 4 or 7 in practice, ≤7)
offset 1..len : uid     (uidLen raw bytes, PN532/transmission order)
```

Total length = `1 + uidLen`.

### Example — 4-byte card `04 A2 0B C4`
```
04 04 A2 0B C4
└┬ └──────┬─────┘
 │        └ uid bytes 04 A2 0B C4
 └ uidLen = 0x04
```
Note the first two bytes are both `0x04` here purely by coincidence (length 4, and
uid[0] also = 0x04). Parse strictly: byte[0] = length, byte[1..] = UID.
Normalize uid → `"04a20bc4"`.

### Example — 7-byte card `04 9A 1B 2C 3D 4E 5F`
```
07 04 9A 1B 2C 3D 4E 5F
```
Normalize → `"049a1b2c3d4e5f"`.

The firmware does **not** debounce across the BLE boundary specially — but it does
ignore the same UID re-read within 3 s (`NFC_RESCAN_COOLDOWN_MS`), so you get one
notify per real tap, not a stream while the card sits on the reader.

---

## 4. NFC_ROSTER — app → mat (WRITE)

Pushes the set of **registered** UIDs into the mat's flash-backed cache so that
**offline** taps can be recognized. (Online, the mat doesn't need the roster — it just
forwards UIDs to you.)

Two commands. **One UID per write** (no batching):

### Add a known UID — `0x01`
```
offset 0      : 0x01      (cmd = ADD)
offset 1      : uidLen    (uint8, ≤7)
offset 2..    : uid       (uidLen raw bytes, same order as NFC_SCAN)
```
Idempotent: adding a UID already present is a no-op. If the roster is full (32) the add
is silently dropped (logged on serial only).

Example — add `04 A2 0B C4`:
```
01 04 04 A2 0B C4
```
Example — add `04 9A 1B 2C 3D 4E 5F`:
```
01 07 04 9A 1B 2C 3D 4E 5F
```

### Clear the whole roster — `0x02`
```
offset 0 : 0x02      (cmd = CLEAR)
```
Single byte: `02`.

### Roster management guidance
- **There is no single-UID remove.** To change the roster, send `0x02` (clear) then
  re-add the current set with `0x01` writes.
- **Max 32 UIDs.** Adds beyond 32 are dropped.
- **Recommended: push the full roster on every BLE connect.** The mat persists the
  roster in flash, but it cannot know when your Firestore roster changed, and a flash
  cache can drift. Cheapest correct pattern: on connect, send `0x02` then one `0x01`
  per registered card. (32 writes worst case — trivial.)

---

## 5. NFC_OFFLINE — sync handshake (NOTIFY + WRITE)

Same characteristic carries app→mat **commands** (WRITE) and mat→app **session
records** (NOTIFY). They never collide: commands are writes, records are notifications.

### Commands (app → mat, WRITE)
```
0x20 : DUMP  — stream all buffered sessions as notifications (one notify per session)
0x10 : ACK   — clear the buffer (call only after you've durably stored/uploaded them)
```
Single-byte writes: `20` to request, `10` to acknowledge.

### Session record (mat → app, NOTIFY) — one notify per session
```
offset 0            : uidLen      (uint8, ≤7)
offset 1..uidLen    : uid         (uidLen raw bytes, same order as elsewhere)
next 2 bytes        : reps        (uint16, LITTLE-ENDIAN)
next 4 bytes        : durationMs  (uint32, LITTLE-ENDIAN)  — active window length, ms
```
Total length = `1 + uidLen + 2 + 4` = **11 bytes (4-byte UID)** or **14 bytes (7-byte UID)**.
`durationMs` = time from first attributed rep to last attributed rep in that session
(0 if only one rep).

### Framing — **GAP (read carefully)**
- The mat sends `bufferedCount` notifications back-to-back (≈20 ms apart), **one per
  session**. Each notify is self-delimiting (length is implied by `uidLen` in byte 0).
- **There is NO count header, NO length prefix beyond `uidLen`, and NO end-of-dump
  marker.** If `bufferedCount == 0`, the mat sends **nothing** in response to `0x20`.
- Consequence for your parser: you cannot know from the protocol alone when the dump is
  complete. Today you must treat "no further notify within ~300–500 ms after the last
  one" as end-of-dump, and handle the zero-session case purely by timeout.
- **Proposed fix (I can implement):** prepend a header notify `[0x00][count:u8]` before
  the records, or append an end marker notify `[0x00]` (uidLen=0 is otherwise illegal,
  so it's an unambiguous sentinel). Tell me which you prefer and I'll add it.

### Order of operations (safe sync)
1. App enables notifications on NFC_OFFLINE.
2. App writes `0x20`.
3. App receives 0..N session-record notifies.
4. App durably persists/uploads all of them.
5. **Only then** app writes `0x10` to clear the mat's buffer.

If you ack before durable upload and the app dies mid-upload, those sessions are lost —
the mat has already cleared them. Ack last.

### Buffer cap
- `NFC_MAX_BUFFERED = 32`. When full, **new finalized sessions are dropped** (logged on
  serial). So sync opportunistically; don't let 32 accumulate.

### Real multi-session dump example
Two buffered sessions:

Session 1 — card `04 A2 0B C4`, 42 reps, 125000 ms:
```
04 04 A2 0B C4 2A 00 48 E8 01 00
│  └────┬────┘ └─┬─┘ └────┬────┘
│       │        │        └ durationMs LE = 0x0001E848 = 125000
│       │        └ reps LE = 0x002A = 42
│       └ uid 04 A2 0B C4
└ uidLen = 4
```

Session 2 — card `04 9A 1B 2C 3D 4E 5F`, 15 reps, 60000 ms:
```
07 04 9A 1B 2C 3D 4E 5F 0F 00 60 EA 00 00
│  └──────────┬─────────┘ └─┬─┘ └────┬────┘
│             │             │        └ durationMs LE = 0x0000EA60 = 60000
│             │             └ reps LE = 0x000F = 15
│             └ uid 04 9A 1B 2C 3D 4E 5F
└ uidLen = 7
```

Wire sequence after `0x20`:
```
NOTIFY: 04 04 A2 0B C4 2A 00 48 E8 01 00
NOTIFY: 07 04 9A 1B 2C 3D 4E 5F 0F 00 60 EA 00 00
(no further notify; today: detect end by idle timeout)
```

---

## 6. Timestamps — **GAP, this is the important one**

**The firmware gives you `durationMs` only. There is no wall-clock time, no
millis-since-boot, no RTC, and no boot epoch in the session record.**

- The ESP32 has no battery-backed clock, and offline sessions are created after the app
  disconnects, so the mat has no reference time at all while buffering.
- **So: you must stamp the session at upload time.** Flagged risk: a buffered session
  can be **arbitrarily old** by the time it's uploaded — sessions persist in flash
  across reconnects *and* across power cycles, and the buffer can hold 32. If a session
  was trained yesterday but synced today, an upload-time stamp lands it on the wrong
  date, corrupting daily EXP / streak / daily-goal logic.
- For pure `durationMs` you can place the session's *window* but not its *when*.

### Recommended enhancement (I can implement on request)
The robust no-RTC scheme, given offline sessions and possible reboots:

1. Add a characteristic (or reuse one) for the app to push **current epoch ms** to the
   mat on every connect. Mat stores `epochAtSync` + `millisAtSync` (and a random
   `bootId` generated at boot).
2. At `finalizeOfflineSession()`, compute
   `sessionEndEpoch = epochAtSync + (millis() - millisAtSync)` and store it (uint64) in
   the record, **plus** a `timeValid` flag.
3. `timeValid = false` if no epoch has been pushed since the last reboot (i.e. millis
   epoch base is unknown for this boot). The mat also tags each record with `bootId`.
4. On dump, the mat sends `sessionEndEpoch`, `timeValid`, and at sync time also reports
   its current `millis()`/`bootId` so you can sanity-check drift.
5. Your app: if `timeValid` → trust `sessionEndEpoch` (it's accurate to a few seconds);
   if not → fall back to upload-time stamp and mark the entry approximate.

This makes every session trained *after* an app sync in the same power session
wall-clock-accurate, and only truly-cold sessions (trained after a reboot with no app
contact) fall back to upload stamping. If you want guaranteed accuracy in all cases,
add a DS3231 RTC and I'll read it directly. **Say which you want and I'll build it.**

---

## 7. Rep attribution — CONFIRMED

- **Online (BLE connected):** reps flow over **REP_COUNT `…3319101`** as a cumulative
  `uint16 LE` session counter, notified on every rep (REP_SPEED `…3319102` too). The
  **app owns attribution** — you set the active user from the most recent `NFC_SCAN`
  UID and segment the rep stream yourself. The mat's `repCount` is a single running
  counter, not per-user, and it resets on disconnect.
- **Offline:** reps are tallied locally to the user who last tapped in (`activeReps`),
  and emitted later as the `reps` field in the offline session record.
- **No double-count:** local tallying is guarded by `if (!bleConnected && activeUserIdx
  >= 0)`. When connected, the mat does **not** tally locally — it only notifies
  REP_COUNT. So a rep is either app-attributed (online) or buffered (offline), never
  both. Confirmed.

---

## 8. Edge cases — CONFIRMED

- **Reps before the first offline tap:** **dropped from attribution.** Until a known
  card taps in, `activeUserIdx == -1`, so reps increment only the global display
  counter — they are not added to any user and not buffered.
- **Reps after a session is finalized but before a re-tap:** also dropped — finalize
  resets `activeUserIdx = -1`. The user must tap again to start a new attributed
  session.
- **What finalizes a session (confirmed):**
  1. **Another known user taps in** (the mat closes the previous session first), or
  2. **The app connects** (`onConnect` finalizes any in-progress session so you can pull
     it), or
  3. **30 s of rep inactivity** (`NFC_SESSION_TIMEOUT_MS = 30000`).
  A session with **0 reps is discarded**, not buffered (e.g. a tap with no training).
- **Unknown card offline:** **fully ignored — not buffered, not stored.** Only UIDs
  present in the roster can start an offline session. Unknown cards require the app
  (online) to register them. (Confirmed: `findKnown` returns −1 → logged and dropped.)
- **Buffer full (32):** additional finalized sessions are dropped (logged on serial).

---

## 9. Quick reference — command bytes

| Action                         | Characteristic | Bytes (hex)                         |
|--------------------------------|----------------|-------------------------------------|
| Add roster UID (4-byte ex.)    | NFC_ROSTER     | `01 04 04 A2 0B C4`                 |
| Add roster UID (7-byte ex.)    | NFC_ROSTER     | `01 07 04 9A 1B 2C 3D 4E 5F`        |
| Clear roster                   | NFC_ROSTER     | `02`                                |
| Request offline dump           | NFC_OFFLINE    | `20`                                |
| Ack / clear offline buffer     | NFC_OFFLINE    | `10`                                |

---

## Open items needing your decision (firmware changes I can make)
1. **Offline-dump framing:** add a `[0x00][count]` header or `[0x00]` end-marker so your
   parser has a deterministic end-of-dump. (Recommended.)
2. **Timestamps:** add the epoch-push + `sessionEndEpoch`/`timeValid` scheme in §6, or
   add a DS3231 RTC. (Recommended — current behavior forces upload-time stamping.)
