/* Block copies to and from the PL's AXI window, one 32-bit beat per word.
 *
 * The gateware's host ports accept single 32-bit beats only: a wider or multi-beat access (what a
 * memcpy or a numpy slice copy may emit) gets DECERR and the process dies with SIGBUS. `volatile`
 * pins every access to exactly one 32-bit load or store, in order, so these loops put the same
 * transactions on the bus as pynq.MMIO's word loop, without the Python interpreter in between.
 *
 * Built on the board on first use by riscq.board.fastmmio (gcc -O2 -shared -fPIC).
 */
#define _POSIX_C_SOURCE 199309L
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

void riscq_mmio_write32(volatile uint32_t *dst, const uint32_t *src, size_t nwords) {
    for (size_t i = 0; i < nwords; i++) dst[i] = src[i];
}

void riscq_mmio_read32(uint32_t *dst, const volatile uint32_t *src, size_t nwords) {
    for (size_t i = 0; i < nwords; i++) dst[i] = src[i];
}

/* Many blocks in one call: segment i is lens[i] words at base + offs[i]; the words of all segments
 * are packed back to back in `words`. One call per dispatch instead of one per block. */
void riscq_mmio_write_segs(uint8_t *base, const uint32_t *words, const uint64_t *offs,
                           const uint32_t *lens, size_t nseg) {
    for (size_t s = 0; s < nseg; s++) {
        volatile uint32_t *dst = (volatile uint32_t *)(base + offs[s]);
        for (uint32_t i = 0; i < lens[s]; i++) dst[i] = *words++;
    }
}

void riscq_mmio_read_segs(uint8_t *base, uint32_t *words, const uint64_t *offs,
                          const uint32_t *lens, size_t nseg) {
    for (size_t s = 0; s < nseg; s++) {
        const volatile uint32_t *src = (const volatile uint32_t *)(base + offs[s]);
        for (uint32_t i = 0; i < lens[s]; i++) *words++ = src[i];
    }
}

/* Write only what changes. Each segment carries a pointer to the caller's shadow of that RAM (the
 * words last written and whether each is known); a word goes on the bus only when it is unknown
 * or differs, and the shadow is updated. Returns the number of words written. The caller must
 * route every write to a shadowed region through here, or the shadow goes stale. */
size_t riscq_mmio_write_segs_delta(uint8_t *base, const uint32_t *words, const uint64_t *offs,
                                   const uint32_t *lens, const uint64_t *shadow,
                                   const uint64_t *known, size_t nseg) {
    size_t written = 0;
    for (size_t s = 0; s < nseg; s++) {
        volatile uint32_t *dst = (volatile uint32_t *)(base + offs[s]);
        uint32_t *sh = (uint32_t *)(uintptr_t)shadow[s];
        uint8_t *kn = (uint8_t *)(uintptr_t)known[s];
        for (uint32_t i = 0; i < lens[s]; i++) {
            uint32_t w = *words++;
            if (!kn[i] || sh[i] != w) { dst[i] = w; sh[i] = w; kn[i] = 1; written++; }
        }
    }
    return written;
}

/* ── a whole timeslice in one call ──
 *
 * Hold reset, write the programs that changed, check every active core's image, write the run
 * parameters, release reset, wait for the DONE bits, hold reset again and read the results back.
 * The same bus transactions as the separate calls above issue; the caller's interpreter is not
 * involved between them.
 *
 * Programs are relocated here. A program is described once, by offsets inside a core's memories
 * (a `template`); `bases` says where each memory of each core sits, and the address of a block on
 * core c is the base of its memory on c plus the block's offset. Which program each core holds is
 * kept here too (`resident`, `envlib`), so the caller only says which program is to run where.
 *
 * Everything comes in one array, ctl (uint64):
 *   [0] byte offset of the reset register   [1] of the DONE register   [2] DONE mask
 *   [3] the image magic word                [4] ns to sleep after the load (0: none)
 *   [5] ns the run is expected to take      [6] ns after which the wait gives up
 *   [7] regions per core                    [8] stamps to read per core (0: the one at [9] only)
 *   [9] index of the last shot's stamp
 *   [10] bases: [core][region] = { byte offset of the memory in the window, address of the
 *        caller's shadow words for it, address of its known flags, its size in words };
 *        region 0 is the core RAM, region 1 + c the envelope RAM of channel c
 *   [11] active: rows of two, { template, core }, the cores that run   [12] how many
 *   [13] vals (uint32): each active row's run parameters, back to back
 *   [14] out (uint32): per active row, the stamps ([8] of them, or one), the first stamp, the counter
 *   [15] resident (uint64 per core): id of the template the core holds, 0 parked, ~0 unknown
 *   [16] envlib (uint64 per core): id of the envelope contents the core holds
 *   [17] cores (at most 64)
 *   [18] times (double): [0] load  [1] guard + parameters + release  [2] release -> DONE  [3] read-back (s)
 *   [19] info (uint64): [0] words written by the load  [1] for the parameters
 *        [2] row of the first core whose magic was wrong / whose block did not fit
 *        [3] the last DONE word read  [4] cores loaded  [5] cores parked
 *        [6] cores whose envelope RAMs were written  [7] bytes a load without the shadow would write
 * A template is an array of uint64:
 *   [0] words  [1] regions (uint32)  [2] word offsets (uint64)  [3] lengths (uint32)  [4] count
 *        the image and its tables;                [5]..[9] the same for the envelopes
 *   [10] image end (words): past it, what the RAM holds is not what the host last wrote
 *   [11] word offsets of the run parameters (uint64)  [12] how many
 *   [13] word offset of the magic word  [14] of the timestamps  [15] first stamp  [16] counter
 *        the word before the magic is the program's status word (start.S: __rq_status); the
 *        program writes it when it starts and when it ends, so it is the one word of the image
 *        the RAM does not keep as the host wrote it, and a load leaves it marked unknown
 *   [17] its id (not 0, not ~0)  [18] id of its envelope contents  [19] bytes of a full load
 *   [20] patch words  [21] their word offsets in the core RAM (uint64)  [22] lengths (uint32)  [23] count
 *        blocks written over the image after it, in the same load: what makes the program right
 *        for the position it is placed on (its schedule, the pulse rows of its couplers). A program
 *        placed elsewhere is another template (another id) that shares the image arrays.
 * Returns 0, 1 (an image is not in place: nothing was started), 2 (not DONE in time: the cores
 * are left running for the caller to inspect) or 3 (a block does not fit its memory: nothing was
 * started; blocks before it were written).
 */
static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

static void sleep_ns(uint64_t ns) {
    struct timespec t = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
    nanosleep(&t, NULL);
}

#define BASE_OF(core, reg) (bases + ((core) * nreg + (reg)) * 4)

/* The status word of the program just loaded: the program overwrites it (RUNNING, then DONE | exit
 * code), so the shadow must not claim to know it. Without this a later program whose image holds 0
 * at that offset (a zero start time, a zero parameter) would keep the old program's DONE word. */
static inline void forget_status(const uint64_t *ram, const uint64_t *t) {
    if (t[13] && t[13] - 1 < ram[3]) ((uint8_t *)(uintptr_t)ram[2])[t[13] - 1] = 0;
}

/* One group of a template (the image, or the envelopes) onto one core; -1 if a block does not fit. */
static long write_rel(uint8_t *base, const uint64_t *bases, uint64_t nreg, uint64_t core,
                      const uint64_t *g) {
    const uint32_t *words = (const uint32_t *)(uintptr_t)g[0];
    const uint32_t *regs = (const uint32_t *)(uintptr_t)g[1];
    const uint64_t *offs = (const uint64_t *)(uintptr_t)g[2];
    const uint32_t *lens = (const uint32_t *)(uintptr_t)g[3];
    long written = 0;
    for (uint64_t s = 0; s < g[4]; s++) {
        if (regs[s] >= nreg) return -1;
        const uint64_t *b = BASE_OF(core, regs[s]);
        if (offs[s] + lens[s] > b[3]) return -1;
        volatile uint32_t *dst = (volatile uint32_t *)(base + b[0] + 4 * offs[s]);
        uint32_t *sh = (uint32_t *)(uintptr_t)b[1] + offs[s];
        uint8_t *kn = (uint8_t *)(uintptr_t)b[2] + offs[s];
        for (uint32_t i = 0; i < lens[s]; i++) {
            uint32_t w = *words++;
            if (!kn[i] || sh[i] != w) { dst[i] = w; sh[i] = w; kn[i] = 1; written++; }
        }
    }
    return written;
}

/* A template's patch blocks onto one core's RAM (`ram`: its row of bases); -1 if a block does not fit. */
static long write_patch(uint8_t *base, const uint64_t *ram, const uint64_t *t) {
    const uint32_t *words = (const uint32_t *)(uintptr_t)t[20];
    const uint64_t *offs = (const uint64_t *)(uintptr_t)t[21];
    const uint32_t *lens = (const uint32_t *)(uintptr_t)t[22];
    long written = 0;
    for (uint64_t s = 0; s < t[23]; s++) {
        if (offs[s] + lens[s] > ram[3]) return -1;
        volatile uint32_t *dst = (volatile uint32_t *)(base + ram[0] + 4 * offs[s]);
        uint32_t *sh = (uint32_t *)(uintptr_t)ram[1] + offs[s];
        uint8_t *kn = (uint8_t *)(uintptr_t)ram[2] + offs[s];
        for (uint32_t i = 0; i < lens[s]; i++) {
            uint32_t w = *words++;
            if (!kn[i] || sh[i] != w) { dst[i] = w; sh[i] = w; kn[i] = 1; written++; }
        }
    }
    return written;
}

int riscq_mmio_timeslice(uint8_t *base, const uint64_t *ctl) {
    volatile uint32_t *reset = (volatile uint32_t *)(base + ctl[0]);
    const volatile uint32_t *done = (const volatile uint32_t *)(base + ctl[1]);
    const uint32_t mask = (uint32_t)ctl[2], magic = (uint32_t)ctl[3];
    const double expect = 1e-9 * (double)ctl[5], limit = 1e-9 * (double)ctl[6];
    const uint64_t nreg = ctl[7], n_ts = ctl[8], last = ctl[9];
    const uint64_t *bases = (const uint64_t *)(uintptr_t)ctl[10];
    const uint64_t *active = (const uint64_t *)(uintptr_t)ctl[11];
    const size_t nactive = (size_t)ctl[12];
    const uint32_t *vals = (const uint32_t *)(uintptr_t)ctl[13];
    uint32_t *out = (uint32_t *)(uintptr_t)ctl[14];
    uint64_t *resident = (uint64_t *)(uintptr_t)ctl[15];
    uint64_t *envlib = (uint64_t *)(uintptr_t)ctl[16];
    const uint64_t ncores = ctl[17];
    double *times = (double *)(uintptr_t)ctl[18];
    uint64_t *info = (uint64_t *)(uintptr_t)ctl[19];
    for (int k = 0; k < 8; k++) info[k] = 0;

    double t0 = now_s();
    *reset = 1;
    uint64_t wrote = 0, running = 0;
    for (size_t i = 0; i < nactive; i++) {
        const uint64_t *t = (const uint64_t *)(uintptr_t)active[2 * i];
        const uint64_t core = active[2 * i + 1];
        if (core >= ncores || core >= 64) { info[2] = i; return 3; }
        running |= 1ull << core;
        if (resident[core] == t[17]) continue;           /* the core already holds this program */
        const uint64_t *ram = BASE_OF(core, 0);
        if (t[10] > ram[3]) { info[2] = i; return 3; }
        resident[core] = ~0ull;                          /* until the image is in */
        memset((uint8_t *)(uintptr_t)ram[2] + t[10], 0, (size_t)(ram[3] - t[10]));
        long w = write_rel(base, bases, nreg, core, t);
        if (w < 0) { info[2] = i; return 3; }
        wrote += (uint64_t)w;
        if (t[23]) {                                     /* the position's patches, over the image */
            w = write_patch(base, ram, t);
            if (w < 0) { info[2] = i; return 3; }
            wrote += (uint64_t)w;
        }
        if (t[9] && envlib[core] != t[18]) {             /* the gate library changes: in practice once */
            envlib[core] = 0;
            w = write_rel(base, bases, nreg, core, t + 5);
            if (w < 0) { info[2] = i; return 3; }
            wrote += (uint64_t)w;
            envlib[core] = t[18];
            info[6]++;
        }
        forget_status(ram, t);
        resident[core] = t[17];
        info[4]++;
        info[7] += t[19];
    }
    for (uint64_t core = 0; core < ncores; core++) {     /* a core that stops running: `j .` at reset */
        if ((running >> core) & 1 || resident[core] == 0) continue;
        const uint64_t *ram = BASE_OF(core, 0);
        uint32_t *sh = (uint32_t *)(uintptr_t)ram[1];
        uint8_t *kn = (uint8_t *)(uintptr_t)ram[2];
        if (!kn[0] || sh[0] != 0x6F) {
            *(volatile uint32_t *)(base + ram[0]) = 0x6F; sh[0] = 0x6F; kn[0] = 1; wrote++;
        }
        resident[core] = 0;
        info[5]++;
    }
    info[0] = wrote;
    double t1 = now_s();
    times[0] = t1 - t0;
    if (ctl[4]) { sleep_ns(ctl[4]); t1 = now_s(); }

    for (size_t i = 0; i < nactive; i++) {
        const uint64_t *t = (const uint64_t *)(uintptr_t)active[2 * i];
        const uint64_t *ram = BASE_OF(active[2 * i + 1], 0);
        if (t[13] >= ram[3] || t[14] + (n_ts ? n_ts : last + 1) > ram[3] || t[15] >= ram[3] || t[16] >= ram[3]) {
            info[2] = i; return 3;
        }
        if (*(const volatile uint32_t *)(base + ram[0] + 4 * t[13]) != magic) { info[2] = i; return 1; }
    }
    wrote = 0;
    for (size_t i = 0; i < nactive; i++) {
        const uint64_t *t = (const uint64_t *)(uintptr_t)active[2 * i];
        const uint64_t *ram = BASE_OF(active[2 * i + 1], 0);
        const uint64_t *p_off = (const uint64_t *)(uintptr_t)t[11];
        uint32_t *sh = (uint32_t *)(uintptr_t)ram[1];
        uint8_t *kn = (uint8_t *)(uintptr_t)ram[2];
        for (uint64_t k = 0; k < t[12]; k++) {
            uint64_t o = p_off[k];
            uint32_t w = *vals++;
            if (o >= ram[3]) { info[2] = i; return 3; }
            if (!kn[o] || sh[o] != w) {
                *(volatile uint32_t *)(base + ram[0] + 4 * o) = w; sh[o] = w; kn[o] = 1; wrote++;
            }
        }
    }
    info[1] = wrote;
    *reset = 0;
    double t2 = now_s();
    times[1] = t2 - t1;

    /* sleep through most of the run, then watch the register closely */
    const double margin = 300e-6;
    if (expect > margin) sleep_ns((uint64_t)((expect - margin) * 1e9));
    uint32_t w;
    for (;;) {
        w = *done;
        if ((w & mask) == mask) break;
        double el = now_s() - t2;
        if (el > limit) { info[3] = w; times[2] = el; return 2; }
        if (el > expect + 2e-3) sleep_ns(100000);
    }
    double t3 = now_s();
    times[2] = t3 - t2;
    info[3] = w;

    *reset = 1;                                  /* reset before reading core RAM */
    for (size_t i = 0; i < nactive; i++) {
        const uint64_t *t = (const uint64_t *)(uintptr_t)active[2 * i];
        const uint64_t *ram = BASE_OF(active[2 * i + 1], 0);
        const volatile uint32_t *mem = (const volatile uint32_t *)(base + ram[0]);
        if (n_ts) for (uint64_t k = 0; k < n_ts; k++) *out++ = mem[t[14] + k];
        else *out++ = mem[t[14] + last];
        *out++ = mem[t[15]];
        *out++ = mem[t[16]];
    }
    times[3] = now_s() - t3;
    return 0;
}

/* ── a pipelined timeslice step (two-slot builds, docs/soc/TwoSlotSoftwareGuide.md) ──
 *
 * Called while timeslice N runs from slot 1-s (or while nothing runs). Writes timeslice N+1's
 * programs and run parameters into slot s of its cores (never the running slot, never holding a
 * reset), checks their images, arms the switch to {its cores: slot s}, waits until the switch has
 * fired (N done and idle, N+1 released), then reads N's results from slot 1-s, which no core runs
 * any more. The legacy reset (HOST_RESET) is not touched: the caller released it once, with an
 * empty run mask. Programs that would write envelope RAM are refused (envelopes are shared by the
 * slots and may be in use): use a resident calibration.
 *
 * ctl (uint64):
 *   [0] byte offset of host_ctrl            [1] s, the slot N+1 goes to   [2] the image magic word
 *   [3] regions per core                    [4] bases of slot s ([core][region], as for
 *        riscq_mmio_timeslice; region 0 is slot s of the core RAM, with that slot's shadow)
 *   [5] next: rows {template, core}         [6] how many (0: switch to no cores, e.g. to drain)
 *   [7] vals (uint32): each next row's run parameters   [8] resident of slot s (uint64 per core)
 *   [9] cores (at most 32)                  [10] bases of slot 1-s   [11] prev: rows {template, core}
 *   [12] how many                           [13] out (uint32): per prev row, the stamps ([14] of
 *        them, or the one at [15]), the first stamp, the counter
 *   [14] stamps per prev row (0: one)       [15] index of the last shot's stamp
 *   [16] ns after which the wait gives up   [17] times (double): [0] load + guard + parameters
 *        [1] arm  [2] wait for the switch  [3] read-back (s)
 *   [18] info (uint64): [0] words written for the programs  [1] for the parameters  [2] bad row
 *        [3] cores loaded  [4] switch count after  [5] release_time  [6] done_time
 *        [7] status word  [8] active mask  [9] bytes a load without the shadow would write
 *   [19] switch delay (dspClk cycles)       [20] CLOCK_MONOTONIC deadline (ns) before which the
 *        switch counter is not watched (the call sleeps); 0: watch at once
 * Returns 0, 1 (an image is not in place: nothing armed), 2 (the switch did not fire in time: it
 * stays armed), 3 (a block does not fit), 4 (a program would write envelope RAM) or 5 (the switch
 * unit stayed busy).
 */
#define SW_DONE 0x50
#define SW_RUN_MASK 0x58
#define SW_RUN_SLOT 0x5C
#define SW_DELAY 0x60
#define SW_CMD 0x64
#define SW_COUNT 0x68
#define SW_TIME_LO 0x6C
#define SW_TIME_HI 0x70
#define SW_DTIME_LO 0x74
#define SW_DTIME_HI 0x78
#define SW_STATUS 0x7C
#define SW_ACTIVE_MASK 0x80

static inline uint32_t rd(uint8_t *base, uint64_t off) { return *(const volatile uint32_t *)(base + off); }
static inline void wr(uint8_t *base, uint64_t off, uint32_t v) { *(volatile uint32_t *)(base + off) = v; }

int riscq_mmio_pipe_step(uint8_t *base, const uint64_t *ctl) {
    const uint64_t hc = ctl[0], s = ctl[1], nreg = ctl[3], ncores = ctl[9];
    const uint32_t magic = (uint32_t)ctl[2];
    const uint64_t *bases = (const uint64_t *)(uintptr_t)ctl[4];
    const uint64_t *next = (const uint64_t *)(uintptr_t)ctl[5];
    const size_t nnext = (size_t)ctl[6];
    const uint32_t *vals = (const uint32_t *)(uintptr_t)ctl[7];
    uint64_t *resident = (uint64_t *)(uintptr_t)ctl[8];
    const uint64_t *pbases = (const uint64_t *)(uintptr_t)ctl[10];
    const uint64_t *prev = (const uint64_t *)(uintptr_t)ctl[11];
    const size_t nprev = (size_t)ctl[12];
    uint32_t *out = (uint32_t *)(uintptr_t)ctl[13];
    const uint64_t n_ts = ctl[14], last = ctl[15];
    const double limit = 1e-9 * (double)ctl[16];
    double *times = (double *)(uintptr_t)ctl[17];
    uint64_t *info = (uint64_t *)(uintptr_t)ctl[18];
    for (int k = 0; k < 10; k++) info[k] = 0;
    if (ncores > 32 || s > 1) return 3;

    double t0 = now_s();
    uint64_t wrote = 0;
    uint32_t mask = 0;
    for (size_t i = 0; i < nnext; i++) {
        const uint64_t *t = (const uint64_t *)(uintptr_t)next[2 * i];
        const uint64_t core = next[2 * i + 1];
        if (core >= ncores) { info[2] = i; return 3; }
        mask |= 1u << core;
        if (t[9]) { info[2] = i; return 4; }
        if (resident[core] == t[17]) continue;           /* slot s of this core already holds it */
        const uint64_t *ram = BASE_OF(core, 0);
        if (t[10] > ram[3]) { info[2] = i; return 3; }
        resident[core] = ~0ull;
        memset((uint8_t *)(uintptr_t)ram[2] + t[10], 0, (size_t)(ram[3] - t[10]));
        long w = write_rel(base, bases, nreg, core, t);
        if (w < 0) { info[2] = i; return 3; }
        wrote += (uint64_t)w;
        if (t[23]) {                                     /* the position's patches, over the image */
            w = write_patch(base, ram, t);
            if (w < 0) { info[2] = i; return 3; }
            wrote += (uint64_t)w;
        }
        forget_status(ram, t);
        resident[core] = t[17];
        info[3]++;
        info[9] += t[19];
    }
    info[0] = wrote;
    for (size_t i = 0; i < nnext; i++) {
        const uint64_t *t = (const uint64_t *)(uintptr_t)next[2 * i];
        const uint64_t *ram = BASE_OF(next[2 * i + 1], 0);
        if (t[13] >= ram[3]) { info[2] = i; return 3; }
        if (rd(base, ram[0] + 4 * t[13]) != magic) { info[2] = i; return 1; }
    }
    wrote = 0;
    for (size_t i = 0; i < nnext; i++) {
        const uint64_t *t = (const uint64_t *)(uintptr_t)next[2 * i];
        const uint64_t *ram = BASE_OF(next[2 * i + 1], 0);
        const uint64_t *p_off = (const uint64_t *)(uintptr_t)t[11];
        uint32_t *sh = (uint32_t *)(uintptr_t)ram[1];
        uint8_t *kn = (uint8_t *)(uintptr_t)ram[2];
        for (uint64_t k = 0; k < t[12]; k++) {
            uint64_t o = p_off[k];
            uint32_t w = *vals++;
            if (o >= ram[3]) { info[2] = i; return 3; }
            if (!kn[o] || sh[o] != w) { wr(base, ram[0] + 4 * o, w); sh[o] = w; kn[o] = 1; wrote++; }
        }
    }
    info[1] = wrote;
    double t1 = now_s();
    times[0] = t1 - t0;

    /* arm: {mask, slot word, delay}, then the command; the counter read first is the baseline */
    uint32_t count0 = rd(base, hc + SW_COUNT);
    for (int k = 0; (rd(base, hc + SW_STATUS) >> 31) & 1; k++)
        if (k > 1000000) return 5;
    wr(base, hc + SW_RUN_MASK, mask);
    wr(base, hc + SW_RUN_SLOT, s ? mask : 0u);
    wr(base, hc + SW_DELAY, (uint32_t)ctl[19]);
    wr(base, hc + SW_CMD, 2u);
    double t2 = now_s();
    times[1] = t2 - t1;

    if (ctl[20]) {                                   /* sleep until the deadline, then watch */
        double d = 1e-9 * (double)ctl[20] - now_s();
        if (d > 0) sleep_ns((uint64_t)(d * 1e9));
    }
    uint32_t c, st;
    for (;;) {
        c = rd(base, hc + SW_COUNT);                     /* latches the time words */
        st = rd(base, hc + SW_STATUS);
        if (c != count0 && !(st & 2u)) break;
        if (now_s() - t2 > limit) { info[7] = st; times[2] = now_s() - t2; return 2; }
    }
    /* A COUNT read taken while the switch was still in progress latched a snapshot whose release
     * time is the previous switch's; STATUS, read after it, already shows the switch over. Read
     * COUNT once more now that it is: that latches the snapshot of the finished switch. */
    c = rd(base, hc + SW_COUNT);
    double t3 = now_s();
    times[2] = t3 - t2;
    info[4] = c;
    info[5] = (uint64_t)rd(base, hc + SW_TIME_LO) | ((uint64_t)rd(base, hc + SW_TIME_HI) << 32);
    info[6] = (uint64_t)rd(base, hc + SW_DTIME_LO) | ((uint64_t)rd(base, hc + SW_DTIME_HI) << 32);
    info[7] = st;
    info[8] = rd(base, hc + SW_ACTIVE_MASK);

    /* timeslice N's results, from the slot its cores ran from (no core runs it now) */
    for (size_t i = 0; i < nprev; i++) {
        const uint64_t *t = (const uint64_t *)(uintptr_t)prev[2 * i];
        const uint64_t *ram = pbases + (prev[2 * i + 1] * nreg + 0) * 4;
        if (t[14] + (n_ts ? n_ts : last + 1) > ram[3] || t[15] >= ram[3] || t[16] >= ram[3]) { info[2] = i; return 3; }
        const volatile uint32_t *mem = (const volatile uint32_t *)(base + ram[0]);
        if (n_ts) for (uint64_t k = 0; k < n_ts; k++) *out++ = mem[t[14] + k];
        else *out++ = mem[t[14] + last];
        *out++ = mem[t[15]];
        *out++ = mem[t[16]];
    }
    times[3] = now_s() - t3;
    return 0;
}
