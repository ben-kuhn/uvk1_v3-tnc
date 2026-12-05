# AGENTS.md

Guidance for agents working on this firmware.

## Interoperability is the goal

The TNC must interoperate with the standard amateur packet ecosystem, not just
with the maintainer's station. Reference peers and implementations:

- Dire Wolf (1200 AFSK, 2400 V.26 QPSK, 4800 V.27 8PSK, 9600 G3RUH, IL2P)
- UZ7HO SoundModem / QtSoundModem
- NinoTNC (IL2P/IL2Pc and the GFSK modes)
- other standard KISS/AX.25 TNCs and BBS packages

KU0HN-10 and the Winlink CMS are **test peers only**. "It works against my
BBS" is not acceptance, and the firmware must not be sized, tuned or limited
to that BBS's settings. Support any legal AX.25 window and whatever a standard
peer transmits.

What follows from that:

- KISS is the host contract: any KISS host must work, including binary
  transparency, TXDELAY, p-persistence, slottime, TXTAIL and the mod-8 window.
- Every new mode or framing is judged by whether it interoperates with the
  reference implementations above, not by whether the local BBS accepts it.
- Validate a new mode against a reference implementation (Dire Wolf's
  `gen_packets` and `atest`, NinoTNC, SoundModem) and record how it was tested.
- RF tests against the local BBS are smoke tests. They are not the
  compatibility bar.

This applies equally to the V1/V2 port in `~/dev/uvk5_v1v2-tnc`.
