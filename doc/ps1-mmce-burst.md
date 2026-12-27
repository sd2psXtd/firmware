# READ_SECTORS_BURST (experimental)

Reads sectors of the mounted disc image without an /ACK per byte: up to
990 KiB/s on a real PS1 (750 with a wired controller on the same lines), against
137 KiB/s for `READ_SECTORS`. Only the disc
interface has it. File commands, memory card commands and all other disc commands
keep the /ACK on every byte. A client that does not know the command sees no change.

## Request

All numbers are big endian unless noted. Every byte is acknowledged as usual.

| Console | Card |
|---|---|
| `81 28 18 A5` | as every filesystem command; `A5` requests the fast /ACK |
| handle | `00` |
| first sector, u32 | `00` x4 |
| sector count, u16 | `00` x2 |
| clock mode, high 4 bits; format, low 4 bits | `00` |
| piece size, u16 (at least 256, a multiple of 4) | `00` x2 |
| first piece within the first sector, u8 | `00` |

Formats are those of `READ_SECTORS`: 0 DATA (2048 bytes), 1 RAW_NOSYNC (2340),
2 RAW (2352), 3 FORM2 (2328). Add 4 to the format to accept the status `AC` (below); older
firmware refuses that as INVALID. Only a disc handle is accepted.
An overlay set with SET_DISC_OVERLAY applies here as it does to `READ_SECTORS`.

## Answer

The console clocks one status byte (`00` out):

| Status | Meaning |
|---|---|
| `01` | A piece follows. The /ACK of this byte says that the card is ready for the burst. |
| `02 result count:u32 FF` | End. `result` as in `READ_SECTORS`, `count` in bytes. |
| `F0 FF` | Still loading. Deselect and send the same request again. |
| `AC` | Only if the request asked for it: the rest of this sector is zero. The next byte is a status byte again. |

After `01` the console clocks, at a rate of its choice and **without waiting for
/ACK**: the piece (the last one of a sector may be shorter), then `a` and `b`, both
u32 **little endian**. The card answers the end of the burst with one /ACK; the
next byte is a status byte again, at the normal rate.

**`AC`** stands for all pieces from the next one to the end of the sector, as far as whole
pieces go: `E = min(sector size of the format, 2072) / piece size`, and the pieces from the
current one up to, not including, `E` are zero. In raw formats 2072 leaves out the error
correction, which is not zero; what lies behind piece `E` comes as `01` pieces. The answer
has no sums, so the card never gives it as the first answer of a request: the sums of the
piece before it show that both sides mean the same sector. A sector that is zero from its
first piece on therefore sends that one, unless the piece before it (the sector before) was
in the same request.

There is no session. The console may deselect after any piece. Whatever it still
needs (busy, bad sums, cut transfer) is one more request.

### READ_NEXT_BURST

`81 28 1A A5`, then one byte (`00` comes back): how many sectors after the first sector of
the last request, high 4 bits; first piece, low 4 bits. Everything else is as in the last
`READ_SECTORS_BURST` or `READ_NEXT_BURST`, and the answer is the same. A movie asks for every
sector on its own, so eleven acknowledged bytes less (0.3 ms with a wired controller) are a
tenth of the time.

"The last request" is the last one whose parameters the card received, whatever became of
it. The console uses `1A` only if it got a status byte for its last request, and sends all
parameters again after any error. If the two still disagree (another client in between), the
sums are wrong, because they start from the sector that the console wanted.

### Loading

A request whose sectors are not loaded waits up to 0.2 ms, then answers `F0`. If another
request was answered `F0` before it and still waits, it takes up to 4 ms: two readers
that ask in turn for different things would otherwise load over each other's sectors for
ever. For the same reason a client should keep to one format per place on the disc.

## Clock modes

They say how the card follows SCK during the bursts of this request. A wired controller
loads the line, so its edges get slow: the card sees them late, and the first pulses
after a rest not at all, because the line does not get far enough from its resting level.

| Mode | The card |
|---|---|
| `0` | sends each bit after the rising edge of the one before it. For a clean SCK |
| `8` | the same, with the input's hysteresis off: it sees an edge about 100 ns earlier |
| `C` + n | hysteresis off; sends each bit after the *falling* edge before it, and n bits (0 to 3) before the first clock, for the n pulses it will miss |

Every other value is refused as INVALID. With n > 0 a zero word (4 bytes) comes before
each piece. **It is not in the sums.** SCK must not pause within a piece then, because the
card would miss pulses again after the pause: pause the DMA channels (rule 1) or use a mode
without n.

Which mode works depends on the rate and the wiring; the console tries them once at the
start. Test console, each rate with the first mode that was clean:

| Reload | 4 | 5 | 6 | 7 | 8 | 10 | 12 and up |
|---|---|---|---|---|---|---|---|
| no controller, or a BlueRetro in port 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| wired controller in port 1 | none | E | D | D | D | 8 | 0 |

## Checksum

```
a = 0x31425344 ^ (sector | piece << 20 | format << 26 | handle << 28);  b = 0;
for each 32-bit little endian word w:  a += w;  b += a;
```

`piece` is the index within its sector. The sums start from what the console asked
for, so correct data of another sector, piece, format or disc fails as well. That
matters because the request itself has no checksum.

## Rules for the console

Reload values are for SIO0 (one byte = 8 x reload CPU cycles).

1. **Never let SCK pause for exactly one bit time between two bytes.** The PS1's
   receiver then samples one bit without a clock, and everything after it is
   shifted by one bit. No pause, and pauses of two bits or more, are fine
   (measured at reload `04` to `0A`). This, not the signal quality, limited earlier
   attempts. There are two safe ways to send:
   - *One byte in flight:* write the next byte only two bits after SIO_STAT says that
     everything was sent. Delays of the CPU do no harm. 400 KiB/s at reload `04` beside
     GPU DMA, 220 at `0A` with a wired controller.
   - *Two bytes in flight:* SCK never pauses while the CPU keeps up, 32 cycles per byte
     at reload `04`. That takes 32-bit reads of the data register, four bytes at a time
     (`burst_quad.S`); a loop with a status read per byte is too slow below reload `05`.
     At reload `03` a byte has only 24 cycles. Wait for room (SIO_STAT bit 0) before one byte of
     four, and write the other three 8 x reload cycles after the one before: SCK and the CPU
     run from the same clock (`burst_timed.S`; good at every rate).
     Interrupts must be off and no DMA channel may move data: beside GPU DMA it failed at
     reload `05` to `0C`, beside MDEC DMA 1 to 40 % of the pieces were bad, depending on the
     clock mode. **Clear the enable bits of all seven channels in DPCR (`1F8010F0`, bits 3, 7,
     11, ... 27) for the length of the piece and put them back after it.** A transfer that runs
     waits and goes on where it was. With that about 1 piece in 1000 was bad in movies and
     games on the real PS1 with a wired controller (patcher_v2, all channels, 2026-12-24).
     One piece of 256 bytes is a pause of 0.3 ms for the channels: let a piece be no longer
     than what the game's DMA can wait.
2. **Code that runs with two bytes in flight must be in the instruction cache**,
   including the end of the loop and the step that sends the second byte. One cache
   miss is long enough for a one-bit pause. A miss loads only from the missed word to
   the end of its 16-byte line, so having run a neighbouring instruction is not
   enough. Test with a cold cache and the loop at all four word positions.
   After the last byte SIO_STAT bit 2 (all sent) rises up to one bit before the byte is in the
   FIFO. Wait a byte's time more, or the last word is wrong from reload `0A` on.
3. Check both sums before using the data. Ask again after a bad piece.
   **Do not use one fixed rate.** What the wiring takes differs from setup to setup:
   cables, adapters, and what is plugged into the controller port, which shares the
   lines. Find the fastest clean rate at the start, go to the next slower one when
   too many pieces fail, and try the faster one again from time to time. The
   reference client and patcher_v2 try reload 3, 4, 5, 6, 7, 8, 10, 12, 15, 18, 22, 27
   and 33 (each about a fifth slower) with every clock mode, and after them comes the
   acknowledged read.
4. After about 1000 busy answers send `ABORT` once: an unfinished `READ_SECTORS`
   session of an earlier program may still occupy the card.
5. Use bursts only on a console that completes bytes without /ACK in time. A
   MiSTer SNAC port needs about 1.8 ms per byte then, so time a test burst first.

The reference client is `src/disc_burst.c`, `src/burst_quad.S` and `src/burst_timed.S` of the
ps1-mmce-speed test app.

## The card's side

Nothing here touches the memory card or the filesystem commands: `cmd_reader`,
`dat_writer`, `ack_generator` and the loop in `ps1_memory_card.c` are as before. The state
machine that sends DAT is switched to a burst program after the request is known to be
`READ_SECTORS_BURST` and its status byte `01` was clocked, and back after each piece.

DMA fills its FIFO, SCK alone paces it.

- `burst_writer` (mode 0): each bit goes out right after the edge that sampled the previous
  one. It ignores SCK for 8 cycles (33 ns) after each edge, so an edge that rings would not
  count twice; the shortest regular SCK level is 59 ns.
- `burst_slow` (the others): the same for slow edges, on the falling edge for mode `C`.

The end of a burst is known from the number of bytes `cmd_reader` received. Without
hysteresis that number is wrong: `cmd_reader` has no filter and counts slow edges twice. So in
the other modes the end is: the writer has nothing left and SCK has been high for 2 us. Then
`cmd_reader` starts again, before the /ACK.

Three sectors (the requested one and the next two) are kept ready in RAM with their sums.

Bits timed by the card at an agreed rate, instead of following SCK, work as well but
gain nothing: no clock edge is lost at these rates.

### Sound of audio tracks

The console's CD controller can play XA-ADPCM sectors from its own memory, but not the samples of an audio track.
So the card offers the tracks in that form. Sector `0x60000 + n` is the sound of the disc's sectors 4n to 4n + 3, made
when it is loaded:

- Format `RAW_NOSYNC` only: a header with the time of sector 4n, a subheader for 37.8 kHz stereo with 4 bits, 18 sound
  groups, the rest zero. Four sectors (2352 samples at 44.1 kHz) are exactly one of these (2016 at 37.8 kHz), so the
  console plays 18.75 a second and nothing drifts. Any other format is refused.
- What is not on an audio track is silent. Behind the end of the disc the request is refused, and also on a disc with
  more than 0x60000 sectors or in an image with 2048-byte sectors.
- Consecutive sectors belong together: the resampler and the ADPCM filters go on from the one before. After a jump the
  first block refers to nothing that came earlier.
- `ps1_mmce_fs_sound.c` does the work and knows nothing of the card. Its state lies in the scratch memory of the disc
  commands, no RAM was added.

### What the lines look like

Sampled at the pin every 4.2 ns during bursts.

- **Without a wired controller** SCK does not ring visibly: 14.4 million levels, none
  shorter than 7 samples. With the pad's hysteresis on low levels vary from 7 to about
  21 samples, with 12 of 7.2 million at 7 or 8; with it off from 14 to 21. So the edges are
  slow rather than bouncing.
- **With one** the card sees no clock at all below reload `0C` with hysteresis on. With it off
  it sees every pulse but the first ones: 1 after a rest at reload 6 to 8, 2 at reload 5; at
  reload 4 it never sees any. The edges it does see come about 130 ns late (235 ns with
  hysteresis), which is more than half a bit at these rates: hence the falling edge.
- Drive strength and slew rate of DAT made no difference.

### How many sectors end in zeros

Share of the 412-byte pieces (movies) or 256-byte pieces (data) of whole discs that `AC` saves:

| | Movie sectors | Data sectors |
|---|---|---|
| Ape Escape | 58 % | 18 % |
| NFS III, Devil Dice, Wild Arms, Tekken 3 | 19 to 22 % | 2 to 32 % |
| Metal Gear Solid, Syphon Filter 2, Vagrant Story, Street Sk8er | 16 to 17 % | 5 to 77 % |
| Soul Reaver, Ridge Racer Type 4, Resident Evil 2 | 7 to 12 % | 6 to 55 % |

The card finds the zeros when it loads a sector, together with the sums. The console cannot
know them from the movie's own headers: some games keep data behind the size they state.

## Measurements

Real PS1, sd2psx in port 1, `disc-speed.exe`, KiB/s, 2048-byte pieces, up to 16 sectors per
request, 2026-12-23. 64 MiB without a bad piece in both cases.

| Reload | 4 | 5 | 6 | 7 | 8 | 10 | 12 | 15 | 18 | 22 | 27 | 33 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| no controller | 993 | 800 | 577* | 505* | 447* | 366* | 309* | 250* | 211* | 174* | | |
| wired controller | - | 778 | 656 | 564 | 493 | 400 | 342 | 269 | 225 | 184 | 150 | 116* |

\* 256-byte pieces. With the wired controller about 0.6 % of the pieces were bad at reload 8,
none at the others.

No controller, firmware r9, 2026-12-24, the soak test with checked data, one level after the other:

| Reload | 4 | 5 | 6 | 7 | 8 | 10 | 12 |
|---|---|---|---|---|---|---|---|
| 256-byte pieces | 774 | 649 | 558 | 490 | 436 | 358 | 304 |
| 2048-byte pieces | 971 | 785 | 659 | 568 | 499 | 402 | 336 |

At reload 4, 2048-byte pieces, by sectors per request:

| | 2 | 4 | 8 | 16 | 32 | 64 |
|---|---|---|---|---|---|---|
| sequential | | 934 | 962 | 972 | 982 | 988 |
| random | 584 | 741 | 847 | 914 | 954 | 973 |

`READ_SECTORS` with every byte acknowledged: 129 to 137.

The timed loop, no controller, firmware r9, 2026-12-27, 16 sectors per request. Reload 3 needs clock
mode 8 or C, with mode 0 no piece is good; the others in mode 0. About 300 MiB at reload 3 and 3 MiB
at each of the others, without a bad piece:

| Reload | 3 | 4 | 5 | 6 | 7 | 8 | 10 | 12 | 15 | 18 | 22 | 27 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 412-byte pieces | 1075 | 849 | 699 | 594 | 517 | 457 | 371 | 313 | 253 | 212 | 166 | 143 |
| 2048-byte pieces | 1270 | 970 | 784 | 658 | 567 | 498 | 400 | 335 | 269 | 224 | 184 | 150 |

One reload, older loop, 2026-12-21:

| | KiB/s |
|---|---|
| sequential, 1 / 4 / 16 sectors per request | 629 / 751 / 790 |
| random, 1 / 4 / 16 sectors per request | 417 / 651 / 759 |
| pieces of 256 / 512 / 1024 / 2048 bytes | 677 / 742 / 780 / 800 |
| during GPU linked-list DMA (one byte in flight) | 275 to 398 |
| `READ_SECTORS`, 1 / 16 sectors | 122 / 137 |

An SD card can have slow moments of its own: the test card spends about 1.4 s, every two minutes
of reading the same megabyte, with 34 ms per read. The answer is `F0` during that time.

No bad piece in more than 200,000. Injected faults (wrong sector, format or piece,
extra clocks, phantom bits, cut transfers, flipped bits) were all noticed and
repaired. With every burst damaged the client ended up at `READ_SECTORS`, with
correct data.
