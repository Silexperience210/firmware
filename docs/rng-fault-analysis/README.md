# RNG fault handling in 5.6.0 / 1.5.0Q / 4.2.0 turns a transient TRNG error into a permanent failure

**Affects:** `stm32/COLDCARD_MK4/rng.c`, `stm32/COLDCARD/rng.c` (`COLDCARD_Q1/rng.c` is a symlink to the Mk4 file), as shipped in the 2026-07-31 hotfix (commit `ca724637`, "fixes rng").

**Summary:** the entropy fix is correct — `rng_get()` now resolves to the board TRNG accessor instead of MicroPython's software fallback. But `rng_get_or_fault()` has no recovery path for the STM32 RNG error flags, so a single seed error latches the peripheral into a state the code can never clear. Every subsequent call times out and raises `OSError(EFAULT)`, forever. Because `rng_get()` is now on the keypad scan path, which runs from an IRQ callback before login, that exception is not survivable by the user.

---

## 1. What changed

Before the hotfix, with `MICROPY_HW_ENABLE_RNG (0)`, `rng_get()` linked to the `#else` branch of `ports/stm32/rng.c` — a pure software Yasmarang PRNG. It touched no hardware and **could not fail**.

After the hotfix, `stm32/rng.o` is compiled from `/dev/null` and `rng_get()` resolves to:

```c
uint32_t rng_get(void) { return rng_get_or_fault(); }
```

which reads the hardware TRNG and calls `mp_raise_OSError(MP_EFAULT)` on a 10 ms timeout.

This is the right direction. The problem is what happens when the TRNG hiccups.

## 2. The peripheral is never recovered

```c
static void rng_init(void) {
    if (!(RNG->CR & RNG_CR_RNGEN)) {
        __HAL_RCC_RNG_CLK_ENABLE();
        RNG->CR |= RNG_CR_RNGEN;
        // TODO: throw out some samples?
    }
}
```

Per RM0432 §25.3.7 (and RM0351 for the Mk3's L4):

- On a seed error, `SECS` is set and `SEIS` latches. `DRDY` stops asserting.
- **`RNGEN` stays set.** Recovery requires clearing `SEIS` *and then* toggling `RNGEN` off→on.

`rng_init()` only tests `RNGEN`, so in the faulted state it is a no-op. `rng_get_or_fault()` then busy-waits 10 ms and throws — on every call, indefinitely, across reboots of the Python layer.

Two secondary issues in the same function:

- The reference manual says the first word after enabling may be invalid; the `// TODO: throw out some samples?` was never done.
- `RNG->DR` is read without checking whether `SEIS`/`CEIS` latched while waiting, so a suspect word can be returned as good.

## 3. Why this is not survivable

`rng_get()` is now reached from the keypad scan-order shuffle:

```
mempad.py / keyboard.py :: _start_scan()
  -> shuffle(self.scan_order)          # "We scan in random order, because Tempest."
  -> random.randbelow  ->  ngu.random.uniform
  -> _rand_below()  ->  CHIP_TRNG_32()  ->  rng_get()
```

`_start_scan()` is called from `anypress_irq`, a `Pin.irq` callback, at up to 60 Hz, and it runs **before login**. Three or more TRNG reads per keypress, each with a 10 ms worst case, in IRQ context.

An `OSError` there reaches `IMPT.handle_exc` → `die_with_debug` → `ux.show_fatal_error` + `callgate.show_logout(1)`. The user gets an error screen and cannot enter a PIN — so they cannot reach the upgrade menu either. That matches the "stuck on error screen / won't boot" reports following the hotfix.

Note that scan-order randomisation is anti-Tempest hygiene, not a secret. It does not need cryptographic quality and should never be able to take the device down.

## 4. Reproduction

`rng-testbench.c` (attached) mocks `RNG_CR` / `RNG_SR` / `RNG_DR` with the documented flag semantics (`SEIS`/`CEIS` sticky until software clears them; `SECS`/`CECS` read-only, cleared by hardware when the condition ends) and runs both the shipped and the patched `rng_get()`.

```
$ gcc -O1 -o rng-testbench rng-testbench.c && ./rng-testbench

== A. nominal hardware ==
  shipped                                  : ok (1000 calls)
  PATCHED                                  : ok (1000 calls)

== B. transient seed error, then back to normal ==
  shipped (during glitch)                  : RAISED OSError_EFAULT
  shipped (after glitch)                   : RAISED OSError_EFAULT
      RNGEN=1 SEIS=1
  PATCHED (during glitch)                  : RAISED OSError_EFAULT
  PATCHED (after glitch)                   : ok (50 calls)
      RNGEN=1 SEIS=0

== C. hard failure (48MHz PLLSAI1 clock absent) ==
  PATCHED (must still raise)               : RAISED OSError_EFAULT

== D. glitch 1-in-5, 5000 reads ==
  PATCHED : 1000 exceptions / 5000
  shipped : 5000 exceptions / 5000
```

Case B is the bug: the shipped code stays dead after the fault condition is gone. Case C confirms the patch does not trade robustness for degraded entropy — a genuine hardware failure still raises rather than silently falling back.

## 5. Proposed fix

`coldcard-rng-antibrick.patch` (attached, applies cleanly to `master`), 4 files:

**`stm32/COLDCARD_MK4/rng.c` and `stm32/COLDCARD/rng.c`**

- `rng_reset()`: enable clock, clear `RNGEN`, clear `SEIS`/`CEIS`, set `RNGEN`, discard the first word.
- `rng_init()`: trigger a reset when `RNGEN` is clear **or** any error flag is set.
- `rng_try_once()`: non-throwing single attempt; refuses the word if an error latched during the wait.
- `rng_get_or_fault()`: up to `RNG_MAX_ATTEMPTS` (3), resetting between attempts, then raise as before.

No change to the throw-on-persistent-failure contract, and no fallback to software entropy.

**`shared/mempad.py` and `shared/keyboard.py`**

Wrap `shuffle(self.scan_order)` in `try/except`. Defence in depth: an RNG fault should degrade the Tempest mitigation, not brick the device at the login screen.

## 6. Caveats

- Register behaviour was validated against a mock built from RM0432/RM0351, not against silicon. The `SEIS`-sticky recovery sequence is documented, but the patch should be confirmed on a real Mk4/Q before merging.
- This is preventive only. It does not recover devices that are already stuck.
- I have not been able to confirm the field reports independently; the causal chain above is derived from the source, not from a device I bricked.
