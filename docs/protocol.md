# F5000LFP expansion bus — protocol notes

Captured passively on a Pecron F5000LFP (BMS firmware 1.0.3), November 2026.

## Physical

- RS485 on the two left signal pins of the XT120 2+4 expansion port.
- 115200 baud, 8 data bits, no parity, 1 stop bit.
- Modbus-RTU style frames, CRC-16/Modbus (poly 0xA001, init 0xFFFF, little-endian on the wire).

## Traffic pattern (~3 s cycle)

```
00 03 82 02 00 32 4C 76     poll slot 00   (no reply)
01 03 82 02 00 32 4D A7     poll slot 01   (no reply)
...                          slots 02-05    (no reply; expansion-pack slots)
FF 03 82 02 00 32 58 79     poll internal BMS
FF 03|04 32 <50 bytes> <crc> BMS reply (page alternates)
FE 10 00 00 00 11 22 <34 bytes> <crc>   identity broadcast (no reply)
```

Polls are ~200 ms apart; there is a quiet gap of ~1 s after the broadcast.

### Deviations from standard Modbus

- Slave addresses `00` (Modbus broadcast) and `FF`/`FE` are outside the valid 1–247 range.
- The reply's byte count is `0x32` (50) for a request of 50 *registers*; standard Modbus
  would return 100 bytes.
- The reply's function byte alternates `03` / `04` for identical `03` requests. It works as a
  **page number**, not a function code.

## Page 03 — live data (50 bytes)

| Offset | Size | Meaning |
|---|---|---|
| 0–31 | 16 × u16 BE | Cell 1–16 voltage, mV |
| 32–33 | u16 BE | Pack voltage, mV |
| 34–36 | 3 × u8 | Temperatures, °C + 50 |
| 37 | u8 | Current direction: 1 = charge, 0 = discharge |
| 38–39 | u16 BE | Current magnitude, 0.01 A |
| 40 | u8 | SOC, % |
| 41 | u8 | Charging flag (toggles with charge-current pulses at full) |
| 42–43 | u16 BE | **Pack energy capacity, Wh.** `0x1324` = 4900 on the F5000 (nameplate 5120 Wh; the ~4% gap is likely usable/SOH derating). Confirmed by emulation — the head unit computes combined SOC as a capacity-weighted mean, `Σ(SOCᵢ·Whᵢ) / Σ(Whᵢ)`. See [Expansion emulation](#expansion-emulation-active). Previously logged as two unknown constants (19, 36). |
| 44–47 | u8 | Always 0 so far |
| 48–49 | u16 BE | Discharged-charge counter: +1 per ~0.015–0.02 Ah drawn, no change while charging; low after a full charge. Unconfirmed |

## Page 04 — firmware, temperatures, second current (50 bytes)

| Offset | Size | Meaning |
|---|---|---|
| 0–7 | ASCII | BMS firmware, e.g. `1.0.3`, zero-padded |
| 8–18 | 11 × u8 | Temperatures, °C + 50 |
| 19 | u8 | Direction of current 2 (1 = charge) |
| 20–21 | u16 BE | Current 2 magnitude, 0.01 A |
| 22–49 | — | Always 0 so far |

## Identity broadcast (`FE 10 0000 0011 22`, 34 data bytes)

| Offset | Meaning |
|---|---|
| 0–15 | Model, ASCII, zero-padded (`F5000LFP`) |
| 16–17 | `01 0C` (unknown — possibly version or pack count) |
| 18–29 | Device key, ASCII (`F8D8117CB639` = the station's Wi-Fi MAC) |
| 30–33 | Zero |

## Active probing results (read-only, function 03, sent in the post-broadcast gap)

- Requests to `FF` with register `xx02` (`8002`, `8102`, `8202`, `8302`) and length `0x32`
  get the next page in the 03/04 alternation. The **high byte is ignored**.
- Lengths other than `0x32`, registers `xx00`–`xx0F` other than `xx02`, and function `04`
  requests get **no reply**.
- No configuration or settings page was found. The low byte appears to act as a command
  (`02` = status). Unknown command bytes were deliberately not explored further because
  they could trigger actions.
- Probing did not disturb the head unit's polling (0 junk bytes, no missed polls).

## Observations

- Idle draw with DC output on, AC off: about 0.32–0.38 A from the pack (≈ 18–21 W).
- At full charge the station holds ≈ 56.76 V (3.548 V/cell average) and tapers current from
  ~11.5 A to ~1 A in about 12 minutes, then pulses ~0.76 A on and off.
- **Balancing happens during the top-of-charge hold.** Over one overnight cycle the pack was
  held at 56.76 V with ~0 A for about 3 hours. In the first ~2 hours the two highest cells fell
  3.620 → 3.603 V, the lowest cell rose 3.452 → 3.480 V, middle cells moved only 4–7 mV, and
  the spread closed 168 → 123 mV. It then stopped abruptly with the highest cells at ~3.603 V
  (possibly a ~3.60 V threshold or a ~2 h limit), and nothing changed for the last hour.
- Because only the lowest cell rose noticeably while middle cells stayed flat, this looks like
  **active balancing** (charge moved from the highest to the lowest cells) rather than a passive
  bleed. Current resolution (~0.06 A) cannot fully exclude a small bleed.
- No balancing was seen at rest after the hold ended.

## Expansion emulation (active)

Answering the head unit's slot polls makes it enumerate a phantom expansion pack. This was
used to decode the fields the head unit derives from an expansion and how it aggregates them.
All findings below are from emulation on a single F5000 with no real expansion attached.

### Enumerating a phantom pack

- Reply to a slot's `<slot> 03 8202 0032` poll with a well-formed `<slot> 03 32 <50 bytes>
  <crc>` page-03 frame and the head unit accepts it as present. **That is the entire
  handshake** — no presence pin, no identity frame, no voltage match, no page 04 required.
- Up to **6 slots** (`00`–`05`) enumerate independently.
- The head unit exposes only a **page-03 summary** per expansion: slot number, status,
  voltage, current, temperature, SOC. It does **not** relay an expansion's per-cell voltages,
  and feeding an expansion's page 04 adds no further fields — expansions are page-03-only
  downstream.
- Identity is the **slot number**, not array position: a consumer that lists packs by arrival
  order will mis-track them when a middle pack drops (the list re-packs). Key on the slot.

### Combined SOC is capacity-weighted

The head unit's whole-stack SOC is a capacity-weighted mean over the host pack plus every
present expansion:

```
combined_SOC = Σ(SOCᵢ · Wh_capacityᵢ) / Σ(Wh_capacityᵢ)
```

where `Wh_capacityᵢ` is page-03 bytes 42–43. Verified across both axes: varying SOC at fixed
capacity (host 100 % + phantom 30 % → 65 %) and varying capacity at fixed SOC (host 100 % +
phantom 50 % — one pack @4900 → 75 %, three @4900 → 62.5 %, one @14700 → 62.5 %). The host
pack's own capacity solves to ≈ 4900 units ≈ 5120 Wh, so the field is ~1 Wh per count, and
weighting is linear and additive — one slot at 14700 behaves exactly like three slots at 4900.

The head unit recomputes this on a **~90 s lag**; read the combined value at least two minutes
after a change.

### Host pack vs. whole-stack figures

- The host pack's own telemetry (the `FF` reply here) is immune to expansions.
- The head unit's **whole-stack** SOC / runtime are the capacity-weighted aggregate above and
  move with whatever is attached (or emulated). A consumer should keep the two distinct and
  not present the aggregate as the host pack.

### Power path vs. comms

- The XT120 **power poles are always live** at pack voltage, independent of the comms — they
  do not gate on an expansion being present, and emulating a pack (even at a mismatched
  reported voltage) does not change them. Real packs parallel directly; their own BMS governs
  charge/discharge.
- The RS485 comms are **telemetry/accounting only** for the expansion ports; they do not drive
  a contactor or charge control. "Cascade charging" in the app is a display state.
- The one place comms reach the power domain is the head unit's **own output-enable**: its
  low-SOC discharge limit reads the *combined* SOC, so driving the combined value below that
  limit makes the unit cut its DC output.

> **Safety:** the discharge limit on the test unit is 25 %. An emulated 0 %-SOC pack with a
> large capacity dragged the combined SOC to ~6 %, the unit cut DC output, and an Atom powered
> from that output lost power. Keep the combined SOC (and each emulated pack's SOC) above the
> unit's discharge limit.

### Signal pins (XT120 2+4)

Measured relative to pack-negative on the host port:

| Pin | Reading | Role |
|---|---|---|
| Top-left | ~1.3–1.5 V | RS485 (A/B pair) |
| Bottom-left | ~1.3–1.5 V | RS485 (A/B pair) |
| Top-right | ~pack voltage (~52 V), high source impedance | Pack-voltage presence/sense (always live) |
| Bottom-right | floats −0.2…+0.6 V vs pack-neg; 5.5 MΩ to B− | Isolated RS485 ground (bias-tied via a megohm bleed). Use it as the sniffer's RS485 reference, not pack-negative. |

### Active probing — further results

- An **address sweep** of `<addr> 03 8202 0032` across all 256 addresses found **only `FF`**
  responding; no hidden charger/display/second-BMS node.
- **JBD/xiaoxiang-native framing** (`DD A5 03 …`, `DD A5 04 …`) got no reply — the interface is
  Modbus-mode only, even though the payloads are JBD-shaped (the companion Home Assistant
  integration decodes them as `*_jdb`).
- No configuration/settings page is reachable on this bus; balance parameters are not exposed
  here.
