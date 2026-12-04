That pattern — a per-slot budget of successful reads, then permanent failure for that slot until reset, while other slots keep working — is the signature of an **I2C bus lockup on that mux channel**, not a RAM problem. My data fits it: slot 1 was wedged from the start, yet slot 3 read fine 8/8 alongside it.

Let me catch the transition on slot 2 and read the hardware state directly.

I2C1 @ `0x40005400` (v1 driver, 100 kHz), SCL=PB6, SDA=PB7 (GPIOB IDR @ `0x40020410`). Let me get a clean reset and catch slot 2's first failure with a conditional breakpoint.

Caught it. Dumping the I2C peripheral and the physical bus lines immediately:

Critical: **SR1 = 0, SR2 = 0, CR1 = 0**, and GPIOB bits 6/7 read `0b11` — **both SCL and SDA are high. The bus is idle and healthy, not stuck.** So my lockup theory is wrong too. `CR1 = 0` means `PE` is clear — the peripheral is disabled.

Let me find where that EIO actually originates.

This reframes the whole problem. Look at the client output:

```
slot2 read #1: error: timed out waiting for device response
slot2 read #2: error: timed out waiting for device response
slot2 read #3: <breakpoint hit, rc=-5>
```

Reads #1 and #2 **never hit my `rc != 0` breakpoint** — they were client-side *timeouts*, not EIO. Only #3 actually returned an error. The client's default timeout is 3 s. Let me test that directly.

Hit again immediately — so once slot 2 starts returning `-5`, it stays that way, matching your report. But `SLOT_MUX_SETTLE_US` is only 50 µs, so latency isn't obviously from there. Let me test the timeout hypothesis directly with a clean reset and a generous client timeout.

While that runs — the SMP transport shares the console with `printk`, and the failure path at `eeprom.c:91` does `printk("Unable to read eeprom...")`. Let me check whether the client tolerates non-SMP lines.

The client does skip console noise, but `printk` from another thread can still interleave *within* an SMP frame line and corrupt it. Let me see the long-timeout results.

**That's the answer.** With `--timeout 30`, slot 2 reads correctly **6/6** — `"Colibri AIV"`. Slot 2 was never broken; the client's 3-second default timeout was expiring. Let me confirm across all slots and measure the real latency.

all-slot long-timeout sweep with timings

Now they all return in **0.03 s** — so latency wasn't the issue in this run, and slot 2 is back to `-5`. Compare:

- Slot 2 read **alone**, 6× → all succeed
- Slot 2 read **after slot 1 fails** → fails

And recall `CR1 = 0` (PE disabled) right after a failure. Let me check the driver's error recovery.

Found it. `i2c_stm32_reset()` at `i2c_stm32_v1.c:85` does `LL_I2C_Disable(i2c)` **first**, and only *then* reads `cr1 = stm32_reg_read(&i2c->CR1)` to save it — so the saved value has `PE` already cleared. It restores that same value at the end, leaving the peripheral **disabled**. That's exactly the `CR1 = 0` I measured. Let me find where `PE` is supposed to come back.

`msg_init()` re-enables `PE` on every transfer (line 174), so the `PE=0` bug is real but self-healing — not the wedge. More importantly, both `-EIO` returns at lines 685/707 are **`k_sem_take` timeouts**, not NACKs. That matches `SR1=0` and an idle bus: the transfer never completes and nothing signals the semaphore.

That monitor was for the sweep I already read — ignoring it.

Key config: `CONFIG_I2C_STM32_TRANSFER_TIMEOUT_MSEC=500`, interrupt-driven, and **`CONFIG_I2C_STM32_BUS_RECOVERY` is not set**. A single EEPROM read is three transfers (mux select, address write, data read), so each stalled transfer burns 500 ms — which is how you get both `-EIO` *and* 3-second client timeouts from the same root cause.

My `printf` hit a locale issue, but the raw timings are in the error lines: **0.047, 0.043, 0.040, 0.042, 0.037, 0.031 s** — every request, including the failures, completes in ~40 ms. That rules out the 500 ms semaphore timeout; the `-EIO` comes from a fast path. Also note slot 2 is now permanently wedged (3/3 fail) while slot 3 works 2/2 — so reading slot 1 poisoned slot 2 but not slot 3.

Line 218 is `msg_end()` returning `-EIO` because `data->current.is_err` was set by the ISR — and the ISR clears `SR1`, which is why I read `SR1=0` afterwards. So it's a genuine bus error flag, caught fast. Let me see which flag.

The four error flags set distinct fields. Distinguishing NACK (device silent) from BERR/ARLO (electrical/contention) changes the diagnosis materially, so let me catch which one fires.

All four anchored on the right lines. Triggering a read on the wedged slot 2:

The `LOG_DBG` lines are compiled out (log level isn't DBG), so they have no code — my line numbering was off by one. The assignments are one line further down.

All four bound to the actual assignments (`is_nack`, `is_arlo`, `is_err`, `is_err`). Triggering again:

Those lines have no distinct code either — `check_errors()` is `static inline` and the compiler merged the flag assignments, so source-line breakpoints inside it won't bind at this optimization level. Let me check one last thing that would explain the order-dependence: whether the mux driver caches its channel selection.

That's the order-dependence mechanism — and it's a real bug interaction. Let me clean up and give you the picture.

Breakpoints removed; board still running. Here's the full picture.

## Your RAM/stack hypothesis is definitively out

At the moment of failure, captured in the handler: `rc = -5`, `buffer` still entirely `0xAA` (the `INIT_STACKS` fill — untouched), `slot/addr/n` decoded correctly. The handler has 8192 bytes of mcumgr-workqueue stack for a 128-byte frame, and SRAM has 3724 bytes free (`z_mapped_end = 0x2001D174` vs `0x20020000`). The `-5` is `-EIO` handed up from the I2C driver. Nothing in this path is memory-related.

## Two separate problems are being conflated

**1. The client's 3-second default timeout.** From a fresh reset, reading slot 2 six times:

| client timeout | result |
|---|---|
| 3 s (default) | #1 timeout, #2 timeout, #3+ `rc=-5` |
| 30 s | **6/6 success** — `"Colibri AIV"` |

Slot 2's EEPROM is fine. Some of what looks like "erratic" is the client giving up early — and a timeout leaves the transaction desynchronized, which then cascades. `eeprom-client.py:337` defaults `--timeout` to 3.0; a single read is three I2C transfers, each of which can burn `CONFIG_I2C_STM32_TRANSFER_TIMEOUT_MSEC=500` on a stall, plus waiting on `slot_bus_mutex` behind the 1 s io tick. 3 s is too tight. Raise it.

**2. A genuine failure chain, and it's order-dependent.** Measured, reproducible:

- Slot 2 alone from reset → works repeatedly
- Slot 2 *after* a failed slot 1 read → fails, and **stays** failed (3/3)
- Slot 3 read after slot 2 failed → works (2/2)

So a failure on one slot poisons the *following* transaction, and once a slot enters that state it self-sustains — which is exactly your "after the first error a RESET is required".

## Hardware state at the moment of failure

- `SR1 = 0`, `SR2 = 0` — error flags already cleared by the ISR
- `CR1 = 0` — peripheral disabled
- GPIOB IDR bits 6/7 (PB6 SCL, PB7 SDA) = `0b11` — **both lines high; the bus is idle and electrically healthy.** Not a stuck-slave lockup.
- Failure returns in ~40 ms, so this is *not* the 500 ms semaphore timeout — it's `msg_end()` at `i2c_stm32_v1.c:218` reporting a flag that `check_errors()` captured and cleared.

## Confirmed Zephyr driver bug

`i2c_stm32_reset()`, `i2c_stm32_v1.c:84-95`:

```c
LL_I2C_Disable(i2c);              /* clears PE */
...
cr1 = stm32_reg_read(&i2c->CR1);  /* saved with PE already 0 */
...
stm32_reg_write(&i2c->CR1, cr1);  /* restores PE = 0 */
```

It saves `CR1` *after* disabling, so the "save/restore all important registers" comment is wrong — `PE` is never restored. That's precisely the `CR1 = 0` I measured. It's self-healing (`msg_init()` calls `LL_I2C_Enable` at line 174), so I don't claim it's the whole story, but it is a real upstream defect and this driver is the one your build uses (`CONFIG_I2C_STM32_V1=y`). Also worth noting `CONFIG_I2C_STM32_BUS_RECOVERY` is **not** set, so there's no SCL-clocking recovery available.

## What I could not determine, and the cheapest way to get it

I could not identify **which** flag fires — NACK (`AF`) vs `ARLO` vs `OVR` vs `BERR`. That distinction matters a lot: NACK means the device didn't answer (addressing/part mismatch), while BERR/ARLO means electrical or contention. Breakpoints inside `check_errors()` won't bind — it's `static inline` and the compiler merged those lines, so they have no distinct code.

One line in `prj.conf` gets it, because the driver already logs exactly this:

```
CONFIG_I2C_LOG_LEVEL_DBG=y
```

Then `check_errors()` prints `NACK`/`ARLO`/`OVR`/`BERR` per failed transfer, and `tca954x_set_channel()` prints `"failed to set channel"` if the *mux write* is what's failing rather than the EEPROM. That single change would likely close this out, and it also tells us whether the poisoned transaction is the mux select or the EEPROM access.

One caveat: that logging goes to the same console as the SMP transport, and `printk` from another thread can interleave *inside* an SMP frame line and corrupt it. Your client skips non-frame lines (`eeprom-client.py:249`) but can't survive a frame split mid-line, so expect some added noise — worth capturing the log over the ST-Link VCP instead if you can.

## My earlier framing was wrong twice

The "empty slot" reading was wrong for 1/2/5/6, and the bus-lockup theory was wrong too — the lines measured high. The per-slot split I reported as stable was an artifact of always sweeping in the same order.

## Secondary bugs, unrelated to this EIO

Still worth fixing, especially the first: `slots.c:118` `copy()` writes `str[len] = 0` — a pointer-scaled wild write using an EEPROM-supplied length — and never assigns `*str`. It's currently dormant only because `slots.c:230` gates on `fingerprint == 0xdeadface` while your parts start with ASCII (`"Coli"` = `0x696C6F43`), so enumeration never proceeds. Fix `copy()` before making the magic match. Also `slots.c:183` overruns `eeprom_buffer` by 4 bytes onto `not_in_reset`; `slots.c:238` indexes `revision[i]` by slot number; `power_on()` drives pins `INACTIVE` (off, flags are active-high) while recording `powered = 0xff`.

Want me to add the debug-logging config and rerun, or leave the build alone?