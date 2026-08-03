// Reproduction harness: Coldcard rng_get() before vs after the 2026-07-31 hotfix.
// Mocks the STM32L4 RNG peripheral (RNG_CR / RNG_SR / RNG_DR) per RM0432.
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>

/* ---------- mocked STM32L4 RNG peripheral ---------- */
#define RNG_CR_RNGEN   (1u<<2)
#define RNG_SR_DRDY    (1u<<0)
#define RNG_SR_CECS    (1u<<1)   // clock error current status
#define RNG_SR_SECS    (1u<<2)   // seed  error current status
#define RNG_SR_CEIS    (1u<<5)
#define RNG_SR_SEIS    (1u<<6)

static struct { uint32_t CR, SR, DR; } RNG_hw;
static int clk48_on = 1;         // PLLSAI1 48MHz feeding the RNG
static int inject_seed_error = 0;
static uint32_t hw_counter = 0xdeadbeef;
static uint32_t tick = 0;

static void hw_step(void) {           // called every "1 ms" of HAL_GetTick
    tick++;
    if (!(RNG_hw.CR & RNG_CR_RNGEN)) { RNG_hw.SR &= ~RNG_SR_DRDY; return; }
    // SECS/CECS are read-only "current status": hardware clears them itself
    // when the condition goes away. SEIS/CEIS are sticky until sw clears them.
    if (clk48_on)          RNG_hw.SR &= ~RNG_SR_CECS;
    if (!inject_seed_error) RNG_hw.SR &= ~RNG_SR_SECS;

    if (!clk48_on) {                  // RM: no 48MHz clock -> CECS, never DRDY
        RNG_hw.SR |= RNG_SR_CECS | RNG_SR_CEIS;
        RNG_hw.SR &= ~RNG_SR_DRDY;
        return;
    }
    if (inject_seed_error) {          // RM: SEIS latches, DRDY stays 0 until
        RNG_hw.SR |= RNG_SR_SECS | RNG_SR_SEIS;  // SEIS cleared AND RNGEN toggled
        RNG_hw.SR &= ~RNG_SR_DRDY;
        return;
    }
    if (RNG_hw.SR & RNG_SR_SEIS) {    // sticky: still faulted
        RNG_hw.SR &= ~RNG_SR_DRDY;
        return;
    }
    hw_counter = hw_counter*1664525u + 1013904223u;
    RNG_hw.DR = hw_counter;
    RNG_hw.SR |= RNG_SR_DRDY;
}
static uint32_t HAL_GetTick(void){ hw_step(); return tick; }
static uint32_t rd_DR(void){ RNG_hw.SR &= ~RNG_SR_DRDY; return RNG_hw.DR; }

/* ---------- exception plumbing (stand-in for MicroPython NLR) ---------- */
static jmp_buf nlr; static const char *exc;
#define mp_raise_OSError(e) do{ exc=#e; longjmp(nlr,1);}while(0)

/* ================= BEFORE the fix =================
   micropython/ports/stm32/rng.c with MICROPY_HW_ENABLE_RNG == 0
   -> pure software PRNG, hardware never touched, CANNOT fail. */
static uint32_t old_rng_get(void){
    static int seeded=0; static uint32_t pad=0,n=0,d=0; static uint8_t dat=0;
    if(!seeded){ seeded=1;
        pad = 0x0027001Au ^ 0x00001234u;   // UID ^ SysTick->VAL
        n   = 0x00104530u;                 // RTC->TR  (BCD hh:mm:ss)
        d   = 0x00000042u;                 // RTC->SSR (sub-second)
    }
    pad += dat + d*n; pad = (pad<<3)+(pad>>29);
    n = pad|2; d ^= (pad<<31)+(pad>>1);
    dat ^= (char)pad ^ (d>>8) ^ 1;
    return pad ^ (d<<5) ^ (pad>>18) ^ (dat<<1);
}

/* ================= AFTER the fix =================
   stm32/COLDCARD_MK4/rng.c :: rng_get() -> rng_get_or_fault() */
#define RNG_TIMEOUT_MS 10
static uint32_t last_value;
static void rng_init(void){
    if(!(RNG_hw.CR & RNG_CR_RNGEN)){       // <-- only re-enables when RNGEN==0
        RNG_hw.CR |= RNG_CR_RNGEN;         //     no SEIS clear, no RNGEN toggle
    }
}
static uint32_t new_rng_get(void){
    rng_init();
    uint32_t start = HAL_GetTick();
    while(!(RNG_hw.SR & RNG_SR_DRDY)){
        if(HAL_GetTick() - start >= RNG_TIMEOUT_MS)
            mp_raise_OSError(OSError_EFAULT);   // <-- NEW: throws
    }
    last_value = rd_DR();
    return last_value;
}
/* board random_buffer(): duplicate-word check, now fed by real TRNG */
static void new_random_buffer(uint8_t *p, size_t count){
    uint32_t last = last_value;
    while(count){
        uint32_t next = new_rng_get();
        if(next == last) mp_raise_OSError(OSError_EEXIST);
        size_t here = count<4?count:4;
        memcpy(p,&next,here); p+=here; count-=here; last=next;
    }
}


static int trial(const char *name, uint32_t(*fn)(void), int n){
    printf("  %-40s : ", name);
    if(setjmp(nlr)==0){ for(int i=0;i<n;i++) fn(); printf("ok (%d calls)\n", n); return 0; }
    printf("RAISED %s\n", exc); return 1;
}

/* ================= PATCHED version ================= */
#define RNG_MAX_ATTEMPTS 3
#define RNG_SR_ERRORS (RNG_SR_SEIS|RNG_SR_CEIS|RNG_SR_SECS|RNG_SR_CECS)
static uint32_t p_last_value;
static void p_rng_reset(void){
    RNG_hw.CR &= ~RNG_CR_RNGEN;
    RNG_hw.SR &= ~(RNG_SR_SEIS|RNG_SR_CEIS);
    RNG_hw.CR |= RNG_CR_RNGEN;
    uint32_t start = HAL_GetTick();
    while(!(RNG_hw.SR & RNG_SR_DRDY)){ if(HAL_GetTick()-start >= RNG_TIMEOUT_MS) return; }
    (void)rd_DR();
}
static void p_rng_init(void){
    if(!(RNG_hw.CR & RNG_CR_RNGEN) || (RNG_hw.SR & RNG_SR_ERRORS)) p_rng_reset();
}
static int p_rng_try_once(uint32_t *out){
    uint32_t start = HAL_GetTick();
    while(!(RNG_hw.SR & RNG_SR_DRDY)){ if(HAL_GetTick()-start >= RNG_TIMEOUT_MS) return 0; }
    if(RNG_hw.SR & RNG_SR_ERRORS){ (void)rd_DR(); return 0; }
    *out = rd_DR();
    return 1;
}
static uint32_t patched_rng_get(void){
    uint32_t v=0;
    for(int a=0;a<RNG_MAX_ATTEMPTS;a++){
        p_rng_init();
        if(p_rng_try_once(&v)){ p_last_value=v; return v; }
        p_rng_reset();
    }
    mp_raise_OSError(OSError_EFAULT);
}

int main(void){
    printf("== A. nominal hardware ==\n");
    trial("shipped          ", new_rng_get, 1000);
    RNG_hw.CR=0;RNG_hw.SR=0;tick=0;
    trial("PATCHED", patched_rng_get, 1000);

    printf("\n== B. transient seed error, then back to normal ==\n");
    RNG_hw.CR=0;RNG_hw.SR=0;tick=0; inject_seed_error=1;
    trial("shipped           (during glitch)", new_rng_get, 50);
    inject_seed_error=0;
    trial("shipped           (after glitch)", new_rng_get, 50);
    printf("      RNGEN=%d SEIS=%d\n", !!(RNG_hw.CR&RNG_CR_RNGEN), !!(RNG_hw.SR&RNG_SR_SEIS));

    RNG_hw.CR=0;RNG_hw.SR=0;tick=0; inject_seed_error=1;
    trial("PATCHED (during glitch)", patched_rng_get, 50);
    inject_seed_error=0;
    trial("PATCHED (after glitch)", patched_rng_get, 50);
    printf("      RNGEN=%d SEIS=%d\n", !!(RNG_hw.CR&RNG_CR_RNGEN), !!(RNG_hw.SR&RNG_SR_SEIS));

    printf("\n== C. hard failure (48MHz PLLSAI1 clock absent) ==\n");
    RNG_hw.CR=0;RNG_hw.SR=0;tick=0; clk48_on=0;
    trial("PATCHED (must still raise)", patched_rng_get, 50);
    clk48_on=1;

    printf("\n== D. glitch 1-in-5, 5000 reads ==\n");
    RNG_hw.CR=0;RNG_hw.SR=0;tick=0; p_last_value=0;
    int fails=0;
    for(int i=0;i<5000;i++){
        inject_seed_error = ((i%5)==0);
        if(setjmp(nlr)==0){ patched_rng_get(); } else fails++;
        inject_seed_error=0;
    }
    printf("  PATCHED : %d exceptions / 5000 lectures\n", fails);

    RNG_hw.CR=0;RNG_hw.SR=0;tick=0; last_value=0; fails=0;
    for(int i=0;i<5000;i++){
        inject_seed_error = ((i%5)==0);
        if(setjmp(nlr)==0){ new_rng_get(); } else fails++;
        inject_seed_error=0;
    }
    printf("  shipped : %d exceptions / 5000 lectures\n", fails);
    return 0;
}
