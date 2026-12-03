/*
 * QEMU MCPX Audio Processing Unit implementation
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
 * Copyright (c) 2026 Will Bonnett
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "hw/xbox/mcpx/apu/apu_int.h"
#include "ep_yrom.h"
#include "hle_freeverb.h"
#include "hle_binaural.h"

#define EP_SUBFRAME_CYCLES 12800
#define GP_MAX_SUBFRAME_CYCLES 100000
#define GP_LLE_FX_GAIN 0.35f

typedef struct {
    double x1, x2, y1, y2;
} EpLfeBiquadState;

static const int16_t ep_silence[256][2] = { 0 };

static HleFreeverbState s_freeverb;
static HleBinauralState s_binaural;
static int s_gp_handshake_subframes = 64;
static EpLfeBiquadState s_lfe_biquads[4];
static bool s_prev_5_1_active;
static bool s_prev_lfe_lpf_enabled;

static inline float clampf(float v, float min_val, float max_val)
{
    if (v < min_val) {
        return min_val;
    }
    if (v > max_val) {
        return max_val;
    }
    return v;
}

static inline double q23_to_double(uint32_t w)
{
    int32_t s = (int32_t)(w << 8) >> 8;
    return (double)s * (1.0 / 8388608.0);
}

static void ep_lfe_filter_reset(void)
{
    memset(s_lfe_biquads, 0, sizeof(s_lfe_biquads));
    s_prev_5_1_active = false;
    s_prev_lfe_lpf_enabled = false;
}

static void ep_lfe_filter_subframe(float ch6[NUM_SAMPLES_PER_FRAME][6])
{
    double a1[4], a2[4], b0[4], b1[4], b2[4];
    for (int s = 0; s < 4; s++) {
        a1[s] = 2.0 * q23_to_double(ep_yrom[s * 5 + 0]);
        a2[s] =       q23_to_double(ep_yrom[s * 5 + 1]);
        b0[s] =       q23_to_double(ep_yrom[s * 5 + 2]);
        b1[s] = 2.0 * q23_to_double(ep_yrom[s * 5 + 3]);
        b2[s] =       q23_to_double(ep_yrom[s * 5 + 4]);
    }

    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        double x = isfinite(ch6[i][3]) ? (double)ch6[i][3] : 0.0;
        for (int s = 0; s < 4; s++) {
            EpLfeBiquadState *st = &s_lfe_biquads[s];
            double y = b0[s] * x + b1[s] * st->x1 + b2[s] * st->x2
                       - a1[s] * st->y1 - a2[s] * st->y2;
            if (!isfinite(y)) {
                y = 0.0;
            } else if (fabs(y) < 1.0e-20) {
                y = 0.0;
            }
            st->x2 = st->x1;
            st->x1 = x;
            st->y2 = st->y1;
            st->y1 = y;
            x = y;
        }
        ch6[i][3] = clampf((float)x, -1.0f, 1.0f);
    }
}

static inline int16_t float_to_s16(float v)
{
    if (v >= 1.0f) {
        return 32767;
    } else if (v <= -1.0f) {
        return -32768;
    }
    return (int16_t)lrintf(v * 32767.0f);
}

static inline uint32_t float_to_24b_clamped(float v)
{
    if (isnan(v)) {
        return 0;
    }
    v = clampf(v, -1.0f, 1.0f);
    double scaled = (double)v * 8388607.0; /* 0x7FFFFF */
    int32_t int24;
    if (scaled >= 8388607.0) {
        int24 = 0x7FFFFF;
    } else if (scaled <= -8388608.0) {
        int24 = -8388608;
    } else {
        int24 = (int32_t)lrint(scaled);
    }
    return (uint32_t)int24 & 0x00FFFFFF;
}
#undef float_to_24b
#define float_to_24b(v) float_to_24b_clamped(v)

void mcpx_apu_update_dsp_preference(MCPXAPUState *d)
{
    static int last_known_dsp_pref = -1;

    if (last_known_dsp_pref != (int)g_config.audio.use_dsp) {
        d->monitor.point = MCPX_APU_DEBUG_MON_GP_OR_EP;
        if (g_config.audio.use_dsp) {
            d->gp.realtime = true;
            d->ep.realtime = true;
        } else {
            d->gp.realtime = false;
            d->ep.realtime = true;
        }
        last_known_dsp_pref = g_config.audio.use_dsp;
    }
}

static void scatter_gather_rw(MCPXAPUState *d, hwaddr sge_base,
                              unsigned int max_sge, uint8_t *ptr, uint32_t addr,
                              size_t len, bool dir)
{
    unsigned int page_entry = addr / TARGET_PAGE_SIZE;
    unsigned int offset_in_page = addr % TARGET_PAGE_SIZE;
    unsigned int bytes_to_copy = TARGET_PAGE_SIZE - offset_in_page;

    while (len > 0) {
        if (page_entry > max_sge) {
            /*
             * Out-of-range scatter-gather entry. Seen after restoring a
             * snapshot into a mismatched machine (e.g. a different BIOS).
             * Don't abort the emulator: reads see zeros, writes are dropped.
             */
            static int warned;
            if (warned++ < 4) {
                fprintf(stderr,
                        "mcpx-apu: scatter-gather entry %u beyond max %u "
                        "(addr 0x%x, %zu bytes), ignoring\n",
                        page_entry, max_sge, addr, len);
            }
            if (!dir) {
                memset(ptr, 0, len);
            }
            return;
        }

        uint32_t prd_address = ldl_le_phys(&address_space_memory,
                                           sge_base + page_entry * 8 + 0);
        // uint32_t prd_control = ldl_le_phys(&address_space_memory,
        //                                     sge_base + page_entry * 8 + 4);

        hwaddr paddr = prd_address + offset_in_page;

        if (bytes_to_copy > len) {
            bytes_to_copy = len;
        }

        if (paddr + bytes_to_copy >= memory_region_size(d->ram)) {
            static int warned_ram;
            if (warned_ram++ < 4) {
                fprintf(stderr,
                        "mcpx-apu: scatter-gather address 0x%" HWADDR_PRIx
                        " outside RAM, ignoring\n", paddr);
            }
            if (!dir) {
                memset(ptr, 0, len);
            }
            return;
        }

        if (dir) {
            memcpy(&d->ram_ptr[paddr], ptr, bytes_to_copy);
            memory_region_set_dirty(d->ram, paddr, bytes_to_copy);
        } else {
            memcpy(ptr, &d->ram_ptr[paddr], bytes_to_copy);
        }

        ptr += bytes_to_copy;
        len -= bytes_to_copy;

        /* After the first iteration, we are page aligned */
        page_entry += 1;
        bytes_to_copy = TARGET_PAGE_SIZE;
        offset_in_page = 0;
    }
}

static void gp_scratch_rw(void *opaque, uint8_t *ptr, uint32_t addr, size_t len,
                          bool dir)
{
    MCPXAPUState *d = opaque;
    // fprintf(stderr, "GP %s scratch 0x%x bytes (0x%x words) at %x (0x%x words)\n", dir ? "writing to" : "reading from", len, len/4, addr, addr/4);
    scatter_gather_rw(d, d->regs[NV_PAPU_GPSADDR], d->regs[NV_PAPU_GPSMAXSGE],
                      ptr, addr, len, dir);
}

static void ep_scratch_rw(void *opaque, uint8_t *ptr, uint32_t addr, size_t len,
                          bool dir)
{
    MCPXAPUState *d = opaque;
    // fprintf(stderr, "EP %s scratch 0x%x bytes (0x%x words) at %x (0x%x words)\n", dir ? "writing to" : "reading from", len, len/4, addr, addr/4);
    scatter_gather_rw(d, d->regs[NV_PAPU_EPSADDR], d->regs[NV_PAPU_EPSMAXSGE],
                      ptr, addr, len, dir);
}

static uint32_t circular_scatter_gather_rw(MCPXAPUState *d, hwaddr sge_base,
                                           unsigned int max_sge, uint8_t *ptr,
                                           uint32_t base, uint32_t end,
                                           uint32_t cur, size_t len, bool dir)
{
    if (sge_base == 0) {
        cur += len;
        if (cur >= end) {
            cur = base + ((cur - base) % (end - base));
        }
        return cur;
    }

    while (len > 0) {
        unsigned int bytes_to_copy = end - cur;

        if (bytes_to_copy > len) {
            bytes_to_copy = len;
        }

        DPRINTF("circular scatter gather %s in range 0x%x - 0x%x at 0x%x of "
                "length 0x%x / 0x%lx bytes\n",
                dir ? "write" : "read", base, end, cur, bytes_to_copy, len);

        if (cur < base || cur >= end || (cur + bytes_to_copy) > end) {
            cur = base;
            break;
        }
        scatter_gather_rw(d, sge_base, max_sge, ptr, cur, bytes_to_copy, dir);

        ptr += bytes_to_copy;
        len -= bytes_to_copy;

        /* After the first iteration we might have to wrap */
        cur += bytes_to_copy;
        if (cur >= end) {
            cur = base;
        }
    }

    return cur;
}

static void gp_fifo_rw(void *opaque, uint8_t *ptr, unsigned int index,
                       size_t len, bool dir)
{
    MCPXAPUState *d = opaque;
    uint32_t base;
    uint32_t end;
    hwaddr cur_reg;
    if (dir) {
        assert(index < GP_OUTPUT_FIFO_COUNT);
        base = GET_MASK(d->regs[NV_PAPU_GPOFBASE0 + 0x10 * index],
                        NV_PAPU_GPOFBASE0_VALUE);
        end = GET_MASK(d->regs[NV_PAPU_GPOFEND0 + 0x10 * index],
                       NV_PAPU_GPOFEND0_VALUE);
        cur_reg = NV_PAPU_GPOFCUR0 + 0x10 * index;
    } else {
        assert(index < GP_INPUT_FIFO_COUNT);
        base = GET_MASK(d->regs[NV_PAPU_GPIFBASE0 + 0x10 * index],
                        NV_PAPU_GPOFBASE0_VALUE);
        end = GET_MASK(d->regs[NV_PAPU_GPIFEND0 + 0x10 * index],
                       NV_PAPU_GPOFEND0_VALUE);
        cur_reg = NV_PAPU_GPIFCUR0 + 0x10 * index;
    }

    uint32_t cur = GET_MASK(d->regs[cur_reg], NV_PAPU_GPOFCUR0_VALUE);

    // fprintf(stderr, "GP %s fifo #%d, base = %x, end = %x, cur = %x, len = %x\n",
    //     dir ? "writing to" : "reading from", index,
    //     base, end, cur, len);

    if (end <= base) {
        return;
    }
    if (cur >= end) {
        cur = base + ((cur - base) % (end - base));
    }
    if (cur < base) {
        cur = base;
    }

    cur = circular_scatter_gather_rw(d,
        d->regs[NV_PAPU_GPFADDR], d->regs[NV_PAPU_GPFMAXSGE],
        ptr, base, end, cur, len, dir);

    SET_MASK(d->regs[cur_reg], NV_PAPU_GPOFCUR0_VALUE, cur);
}

static bool ep_sink_samples(MCPXAPUState *d, uint8_t *ptr, size_t len)
{
    if (d->monitor.point == MCPX_APU_DEBUG_MON_AC97) {
        return false;
    } else if ((d->monitor.point == MCPX_APU_DEBUG_MON_EP) ||
        (d->monitor.point == MCPX_APU_DEBUG_MON_GP_OR_EP)) {
        assert(len == sizeof(d->monitor.frame_buf));
        if (d->is_5_1_active) {
            memcpy(d->monitor.frame_buf, ptr, len);
        }
    }

    return true;
}

static void ep_fifo_rw(void *opaque, uint8_t *ptr, unsigned int index,
                       size_t len, bool dir)
{
    MCPXAPUState *d = opaque;
    uint32_t base;
    uint32_t end;
    hwaddr cur_reg;
    if (dir) {
        assert(index < EP_OUTPUT_FIFO_COUNT);
        base = GET_MASK(d->regs[NV_PAPU_EPOFBASE0 + 0x10 * index] |
                        d->ep.regs[NV_PAPU_EPOFBASE0 + 0x10 * index],
                        NV_PAPU_GPOFBASE0_VALUE);
        end = GET_MASK(d->regs[NV_PAPU_EPOFEND0 + 0x10 * index] |
                       d->ep.regs[NV_PAPU_EPOFEND0 + 0x10 * index],
                       NV_PAPU_GPOFEND0_VALUE);
        cur_reg = NV_PAPU_EPOFCUR0 + 0x10 * index;
    } else {
        assert(index < EP_INPUT_FIFO_COUNT);
        base = GET_MASK(d->regs[NV_PAPU_EPIFBASE0 + 0x10 * index] |
                        d->ep.regs[NV_PAPU_EPIFBASE0 + 0x10 * index],
                        NV_PAPU_GPOFBASE0_VALUE);
        end = GET_MASK(d->regs[NV_PAPU_EPIFEND0 + 0x10 * index] |
                       d->ep.regs[NV_PAPU_EPIFEND0 + 0x10 * index],
                       NV_PAPU_GPOFEND0_VALUE);
        cur_reg = NV_PAPU_EPIFCUR0 + 0x10 * index;
    }

    if (end <= base) {
        return;
    }

    uint32_t cur = GET_MASK(d->regs[cur_reg] | d->ep.regs[cur_reg], NV_PAPU_GPOFCUR0_VALUE);

    // fprintf(stderr, "EP %s fifo #%d, base = %x, end = %x, cur = %x, len = %x\n",
    //     dir ? "writing to" : "reading from", index,
    //     base, end, cur, len);

    if (dir && index == 0) {
        bool did_sink = ep_sink_samples(d, ptr, len);
        if (did_sink) {
            /* Since we are sinking, push silence out */
            assert(len <= sizeof(ep_silence));
            ptr = (uint8_t*)ep_silence;
        }
    }

    /* Circular modulo boundary wrapping relative to base */
    if (cur >= end) {
        cur = base + ((cur - base) % (end - base));
    }
    if (cur < base) {
        cur = base;
    }

    hwaddr sge_base = d->regs[NV_PAPU_EPFADDR] | d->ep.regs[NV_PAPU_EPFADDR];
    unsigned int max_sge = d->regs[NV_PAPU_EPFMAXSGE] | d->ep.regs[NV_PAPU_EPFMAXSGE];

    cur = circular_scatter_gather_rw(d,
        sge_base, max_sge,
        ptr, base, end, cur, len, dir);

    SET_MASK(d->regs[cur_reg], NV_PAPU_GPOFCUR0_VALUE, cur);
    SET_MASK(d->ep.regs[cur_reg], NV_PAPU_GPOFCUR0_VALUE, cur);
}

static void proc_rst_write(DSPState *dsp, uint32_t oldval, uint32_t val)
{
    if (!(val & NV_PAPU_GPRST_GPRST) || !(val & NV_PAPU_GPRST_GPDSPRST)) {
        dsp_reset(dsp);
    } else if (
        (!(oldval & NV_PAPU_GPRST_GPRST) || !(oldval & NV_PAPU_GPRST_GPDSPRST))
        && ((val & NV_PAPU_GPRST_GPRST) && (val & NV_PAPU_GPRST_GPDSPRST))) {
        dsp_bootstrap(dsp);
    }
}

/* Global Processor - programmable DSP */
static uint64_t gp_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = opaque;

    assert(size == 4);
    assert(addr % 4 == 0);

    if (!g_config.audio.use_dsp && s_gp_handshake_subframes < 8) {
        s_gp_handshake_subframes = 8;
    }

    uint64_t r = 0;
    switch (addr) {
    case NV_PAPU_GPXMEM ... NV_PAPU_GPXMEM + 0x1000 * 4 - 1: {
        uint32_t xaddr = (addr - NV_PAPU_GPXMEM) / 4;
        r = dsp_read_memory(d->gp.dsp, 'X', xaddr);
        // fprintf(stderr, "read GP NV_PAPU_GPXMEM [%x] -> %x\n", xaddr, r);
        break;
    }
    case NV_PAPU_GPMIXBUF ... NV_PAPU_GPMIXBUF + 0x400 * 4 - 1: {
        uint32_t xaddr = (addr - NV_PAPU_GPMIXBUF) / 4;
        r = dsp_read_memory(d->gp.dsp, 'X', GP_DSP_MIXBUF_BASE + xaddr);
        // fprintf(stderr, "read GP NV_PAPU_GPMIXBUF [%x] -> %x\n", xaddr, r);
        break;
    }
    case NV_PAPU_GPYMEM ... NV_PAPU_GPYMEM + 0x800 * 4 - 1: {
        uint32_t yaddr = (addr - NV_PAPU_GPYMEM) / 4;
        r = dsp_read_memory(d->gp.dsp, 'Y', yaddr);
        // fprintf(stderr, "read GP NV_PAPU_GPYMEM [%x] -> %x\n", yaddr, r);
        break;
    }
    case NV_PAPU_GPPMEM ... NV_PAPU_GPPMEM + 0x1000 * 4 - 1: {
        uint32_t paddr = (addr - NV_PAPU_GPPMEM) / 4;
        r = dsp_read_memory(d->gp.dsp, 'P', paddr);
        // fprintf(stderr, "read GP NV_PAPU_GPPMEM [%x] -> %x\n", paddr, r);
        break;
    }
    default:
        r = d->gp.regs[addr];
        break;
    }
    DPRINTF("mcpx apu GP: read [0x%" HWADDR_PRIx "] -> 0x%lx\n", addr, r);

    return r;
}

static void gp_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size)
{
    MCPXAPUState *d = opaque;

    qemu_mutex_lock(&d->lock);

    assert(size == 4);
    assert(addr % 4 == 0);

    DPRINTF("mcpx apu GP: [0x%" HWADDR_PRIx "] = 0x%lx\n", addr, val);

    if (addr != NV_PAPU_GPRST) {
        if (!g_config.audio.use_dsp && s_gp_handshake_subframes < 8) {
            s_gp_handshake_subframes = 8;
        }
    }

    switch (addr) {
    case NV_PAPU_GPXMEM ... NV_PAPU_GPXMEM + 0x1000 * 4 - 1: {
        uint32_t xaddr = (addr - NV_PAPU_GPXMEM) / 4;
        // fprintf(stderr, "gp write xmem %x = %x\n", xaddr, val);
        dsp_write_memory(d->gp.dsp, 'X', xaddr, val);
        break;
    }
    case NV_PAPU_GPMIXBUF ... NV_PAPU_GPMIXBUF + 0x400 * 4 - 1: {
        uint32_t xaddr = (addr - NV_PAPU_GPMIXBUF) / 4;
        // fprintf(stderr, "gp write xmixbuf %x = %x\n", xaddr, val);
        dsp_write_memory(d->gp.dsp, 'X', GP_DSP_MIXBUF_BASE + xaddr, val);
        break;
    }
    case NV_PAPU_GPYMEM ... NV_PAPU_GPYMEM + 0x800 * 4 - 1: {
        uint32_t yaddr = (addr - NV_PAPU_GPYMEM) / 4;
        // fprintf(stderr, "gp write ymem %x = %x\n", yaddr, val);
        dsp_write_memory(d->gp.dsp, 'Y', yaddr, val);
        break;
    }
    case NV_PAPU_GPPMEM ... NV_PAPU_GPPMEM + 0x1000 * 4 - 1: {
        uint32_t paddr = (addr - NV_PAPU_GPPMEM) / 4;
        // fprintf(stderr, "gp write pmem %x = %x\n", paddr, val);
        dsp_write_memory(d->gp.dsp, 'P', paddr, val);
        break;
    }
    case NV_PAPU_GPRST:
        if ((val & NV_PAPU_GPRST_GPRST) && (val & NV_PAPU_GPRST_GPDSPRST)) {
            s_gp_handshake_subframes = 64;
        }
        proc_rst_write(d->gp.dsp, d->gp.regs[NV_PAPU_GPRST], val);
        d->gp.regs[NV_PAPU_GPRST] = val;
        break;
    default:
        d->gp.regs[addr] = val;
        break;
    }

    qemu_mutex_unlock(&d->lock);
}

const MemoryRegionOps gp_ops = {
    .read = gp_read,
    .write = gp_write,
};

/* Encode Processor - encoding DSP */
static uint64_t ep_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = opaque;

    assert(size == 4);
    assert(addr % 4 == 0);

    uint64_t r = 0;
    switch (addr) {
    case NV_PAPU_EPXMEM ... NV_PAPU_EPXMEM + 0xC00 * 4 - 1: {
        uint32_t xaddr = (addr - NV_PAPU_EPXMEM) / 4;
        r = dsp_read_memory(d->ep.dsp, 'X', xaddr);
        // fprintf(stderr, "read EP  NV_PAPU_EPXMEM [%x] -> %x\n", xaddr, r);
        break;
    }
    case NV_PAPU_EPYMEM ... NV_PAPU_EPYMEM + 0x100 * 4 - 1: {
        uint32_t yaddr = (addr - NV_PAPU_EPYMEM) / 4;
        r = dsp_read_memory(d->ep.dsp, 'Y', yaddr);
        // fprintf(stderr, "read EP  NV_PAPU_EPYMEM [%x] -> %x\n", yaddr, r);
        break;
    }
    case NV_PAPU_EPPMEM ... NV_PAPU_EPPMEM + 0x1000 * 4 - 1: {
        uint32_t paddr = (addr - NV_PAPU_EPPMEM) / 4;
        r = dsp_read_memory(d->ep.dsp, 'P', paddr);
        // fprintf(stderr, "read EP  NV_PAPU_EPPMEM [%x] -> %x\n", paddr, r);
        break;
    }
    default:
        r = d->ep.regs[addr];
        break;
    }
    DPRINTF("mcpx apu EP: read [0x%" HWADDR_PRIx "] -> 0x%lx\n", addr, r);

    return r;
}

static void ep_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size)
{
    MCPXAPUState *d = opaque;

    qemu_mutex_lock(&d->lock);

    assert(size == 4);
    assert(addr % 4 == 0);

    DPRINTF("mcpx apu EP: [0x%" HWADDR_PRIx "] = 0x%lx\n", addr, val);

    switch (addr) {
    case NV_PAPU_EPXMEM ... NV_PAPU_EPXMEM + 0xC00 * 4 - 1: {
        uint32_t xaddr = (addr - NV_PAPU_EPXMEM) / 4;
        dsp_write_memory(d->ep.dsp, 'X', xaddr, val);
        // fprintf(stderr, "ep write xmem %x = %x\n", xaddr, val);
        break;
    }
    case NV_PAPU_EPYMEM ... NV_PAPU_EPYMEM + 0x100 * 4 - 1: {
        uint32_t yaddr = (addr - NV_PAPU_EPYMEM) / 4;
        dsp_write_memory(d->ep.dsp, 'Y', yaddr, val);
        // fprintf(stderr, "ep write ymem %x = %x\n", yaddr, val);
        break;
    }
    case NV_PAPU_EPPMEM ... NV_PAPU_EPPMEM + 0x1000 * 4 - 1: {
        uint32_t paddr = (addr - NV_PAPU_EPPMEM) / 4;
        // fprintf(stderr, "ep write pmem %x = %x\n", paddr, val);
        dsp_write_memory(d->ep.dsp, 'P', paddr, val);
        break;
    }
    case NV_PAPU_EPRST:
        proc_rst_write(d->ep.dsp, d->ep.regs[NV_PAPU_EPRST], val);
        d->ep.regs[NV_PAPU_EPRST] = val;
        if (!(val & NV_PAPU_GPRST_GPRST) || !(val & NV_PAPU_GPRST_GPDSPRST)) {
            ep_lfe_filter_reset();
        }
        d->ep_frame_div = 0; /* FIXME: Still unsure about frame sync */
        break;
    default:
        d->ep.regs[addr] = val;
        break;
    }

    qemu_mutex_unlock(&d->lock);
}

const MemoryRegionOps ep_ops = {
    .read = ep_read,
    .write = ep_write,
};

void mcpx_apu_dsp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    bool lle_dsp = g_config.audio.use_dsp;
    bool is_headphones = (g_config.audio.endpoint_mode == 1);
    bool run_gp_handshake = (!lle_dsp && (s_gp_handshake_subframes > 0 || (d->ep_frame_div & 31) == 0));

    uint32_t orig_mixbuf[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME] = { 0 };

    /* Write VP results to the GP DSP MIXBUF if GP DSP will execute this frame */
    if (lle_dsp || run_gp_handshake) {
        for (int mixbin = 0; mixbin < NUM_MIXBINS; mixbin++) {
            uint32_t base = GP_DSP_MIXBUF_BASE + mixbin * NUM_SAMPLES_PER_FRAME;
            for (int sample = 0; sample < NUM_SAMPLES_PER_FRAME; sample++) {
                uint32_t w = float_to_24b(mixbins[mixbin][sample]);
                orig_mixbuf[mixbin][sample] = w;
                dsp_write_memory(d->gp.dsp, 'X', base + sample, w);
            }
        }
    }

    bool ep_enabled = (d->ep.regs[NV_PAPU_EPRST] & NV_PAPU_GPRST_GPRST) &&
                      (d->ep.regs[NV_PAPU_EPRST] & NV_PAPU_GPRST_GPDSPRST);

    float wet_fl[NUM_SAMPLES_PER_FRAME] = { 0 };
    float wet_fr[NUM_SAMPLES_PER_FRAME] = { 0 };
    float wet_rl[NUM_SAMPLES_PER_FRAME] = { 0 };
    float wet_rr[NUM_SAMPLES_PER_FRAME] = { 0 };

    bool gp_ran = false;

    /* Step A — GP DSP vs. HLE Freeverb Execution */
    if (lle_dsp) {
        if ((d->gp.regs[NV_PAPU_GPRST] & NV_PAPU_GPRST_GPRST) &&
            (d->gp.regs[NV_PAPU_GPRST] & NV_PAPU_GPRST_GPDSPRST)) {
            dsp_start_frame(d->gp.dsp);
            dsp_set_halt_requested(d->gp.dsp, false);
            dsp_set_cycle_count(d->gp.dsp, 0);
            while (!dsp_get_halt_requested(d->gp.dsp) && d->gp.realtime &&
                   dsp_get_cycle_count(d->gp.dsp) < GP_MAX_SUBFRAME_CYCLES) {
                dsp_run(d->gp.dsp, 1000);
            }
            g_dbg.gp.cycles = dsp_get_cycle_count(d->gp.dsp);
            gp_ran = true;
        }
    } else {
        if (run_gp_handshake &&
            (d->gp.regs[NV_PAPU_GPRST] & NV_PAPU_GPRST_GPRST) &&
            (d->gp.regs[NV_PAPU_GPRST] & NV_PAPU_GPRST_GPDSPRST)) {
            if (s_gp_handshake_subframes > 0) {
                s_gp_handshake_subframes--;
            }
            dsp_start_frame(d->gp.dsp);
            dsp_set_halt_requested(d->gp.dsp, false);
            dsp_set_cycle_count(d->gp.dsp, 0);
            while (!dsp_get_halt_requested(d->gp.dsp) &&
                   dsp_get_cycle_count(d->gp.dsp) < GP_MAX_SUBFRAME_CYCLES) {
                dsp_run(d->gp.dsp, 1000);
            }
            g_dbg.gp.cycles = dsp_get_cycle_count(d->gp.dsp);
        }

        /* Skip dsp_run(d->gp.dsp) in steady-state: zero GP CPU overhead */
        hle_freeverb_set_params(&s_freeverb, g_config.audio.freeverb_roomsize,
                                g_config.audio.freeverb_damp,
                                g_config.audio.freeverb_wet, 1.0f);
        hle_freeverb_process_subframe(&s_freeverb, mixbins, wet_fl, wet_fr,
                                      wet_rl, wet_rr);
    }

    bool gp_modified_bin[NUM_MIXBINS] = { false };
    bool gp_has_audio[6] = { false };
    float gp_ch[6][NUM_SAMPLES_PER_FRAME] = { 0 };

    if (lle_dsp && gp_ran) {
        for (int m = 0; m < NUM_MIXBINS; m++) {
            uint32_t base = GP_DSP_MIXBUF_BASE + m * NUM_SAMPLES_PER_FRAME;
            for (int s = 0; s < NUM_SAMPLES_PER_FRAME; s++) {
                uint32_t cur_val = dsp_read_memory(d->gp.dsp, 'X', base + s);
                if (cur_val != orig_mixbuf[m][s]) {
                    gp_modified_bin[m] = true;
                }
                if (m < 6) {
                    float f = int24_to_float(cur_val);
                    gp_ch[m][s] = f;
                    if (fabsf(f) > 1e-6f) {
                        gp_has_audio[m] = true;
                    }
                }
            }
        }
    }

    /* Step B — Assemble the 6-Channel Internal Frame ch6[32][6] (FL, FR, FC, LFE, RL, RR) */
    float ch6[NUM_SAMPLES_PER_FRAME][6];
    if (lle_dsp && gp_ran) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            for (int b = 0; b < 6; b++) {
                if (b < 2 && gp_modified_bin[b] && gp_has_audio[b]) {
                    float dry_ref = int24_to_float(orig_mixbuf[b][i]);
                    float gp_fx = clampf(gp_ch[b][i] - dry_ref, -1.0f, 1.0f);
                    ch6[i][b] = mixbins[b][i] + GP_LLE_FX_GAIN * gp_fx;
                } else {
                    ch6[i][b] = mixbins[b][i];
                }
            }
        }
    } else if (lle_dsp && !gp_ran) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            for (int b = 0; b < 6; b++) {
                ch6[i][b] = mixbins[b][i];
            }
        }
    } else {
        /* HLE Mode */
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            ch6[i][0] = mixbins[0][i] + wet_fl[i];
            ch6[i][1] = mixbins[1][i] + wet_fr[i];
            ch6[i][2] = mixbins[2][i];
            ch6[i][3] = mixbins[3][i];
            ch6[i][4] = mixbins[4][i] + wet_rl[i];
            ch6[i][5] = mixbins[5][i] + wet_rr[i];
        }
    }

    /* Unify 3D HRTF Submix Accumulation across both LLE and HLE modes */
    static const int corner_to_ch6[4] = { 0, 4, 1, 5 }; /* 0=FL, 1=RL, 2=FR, 3=RR */
    float front_submix_gain = (lle_dsp && gp_ran) ? (1.0f - GP_LLE_FX_GAIN) : 1.0f;
    for (int k = 0; k < 4; k++) {
        uint8_t sb = d->vp.hrtf_submix[k] & 0x1F;
        if (sb >= 6 && sb < 31) {
            /* If rear channels share the same submix bin as front channels,
             * skip rear accumulation to avoid double-summing into the same stereo stage */
            if ((k == 1 && sb == (d->vp.hrtf_submix[0] & 0x1F)) ||
                (k == 3 && sb == (d->vp.hrtf_submix[2] & 0x1F))) {
                continue;
            }
            int ch = corner_to_ch6[k];
            float submix_gain = (ch < 2) ? front_submix_gain : 1.0f;
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                ch6[i][ch] += submix_gain * mixbins[sb][i];
            }
        }
    }

    bool lfe_lpf_enabled = false;
    if (d->is_5_1_active) {
        if (d->ep.dsp && ep_enabled &&
            dsp_read_memory(d->ep.dsp, 'X', 0x0BC0) == 0x18) {
            lfe_lpf_enabled = (dsp_read_memory(d->ep.dsp, 'X', 0x0BCA) & 1) != 0;
        } else {
            lfe_lpf_enabled = true;
        }
    }

    if ((d->is_5_1_active && !s_prev_5_1_active) ||
        (lfe_lpf_enabled && !s_prev_lfe_lpf_enabled)) {
        memset(s_lfe_biquads, 0, sizeof(s_lfe_biquads));
    }
    s_prev_5_1_active = d->is_5_1_active;
    s_prev_lfe_lpf_enabled = lfe_lpf_enabled;

    if (lfe_lpf_enabled) {
        ep_lfe_filter_subframe(ch6);
    }

    int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;

    /* Step C — Route to Output Buffer (surround_buf vs. frame_buf) Based on (d->is_5_1_active, is_headphones) */
    if (d->is_5_1_active && !is_headphones && !g_config.audio.dolby_surround_ltrt) {
        /* Case 1: EEPROM = Surround + Speakers -> Discrete 6-channel LPCM */
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->monitor.surround_buf[off + i][0] = float_to_s16(clampf(ch6[i][0], -1.0f, 1.0f));
            d->monitor.surround_buf[off + i][1] = float_to_s16(clampf(ch6[i][1], -1.0f, 1.0f));
            d->monitor.surround_buf[off + i][2] = float_to_s16(clampf(ch6[i][2], -1.0f, 1.0f));
            d->monitor.surround_buf[off + i][3] = float_to_s16(clampf(ch6[i][3], -1.0f, 1.0f));
            d->monitor.surround_buf[off + i][4] = float_to_s16(clampf(ch6[i][4], -1.0f, 1.0f));
            d->monitor.surround_buf[off + i][5] = float_to_s16(clampf(ch6[i][5], -1.0f, 1.0f));
        }
    } else if (d->is_5_1_active && is_headphones) {
        /* Case 2: EEPROM = Surround + Headphones -> Binaural HRTF 3D Downmix */
        hle_binaural_downmix_subframe(&s_binaural, ch6, &d->monitor.frame_buf[off]);
    } else if (d->is_5_1_active && !is_headphones && g_config.audio.dolby_surround_ltrt) {
        /* Case 3: EEPROM = Surround + Speakers + Dolby Surround Lt/Rt Matrix */
        hle_prologic_ltrt_downmix_subframe(&s_binaural, ch6, &d->monitor.frame_buf[off]);
    } else {
        /* Case 4: EEPROM = Stereo (Speakers or Headphones) */
        if (lle_dsp) {
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                float l = ch6[i][0] + 0.7071f * ch6[i][2] + 0.7071f * ch6[i][4];
                float r = ch6[i][1] + 0.7071f * ch6[i][2] + 0.7071f * ch6[i][5];
                d->monitor.frame_buf[off + i][0] = float_to_s16(clampf(l, -1.0f, 1.0f));
                d->monitor.frame_buf[off + i][1] = float_to_s16(clampf(r, -1.0f, 1.0f));
            }
        } else {
            hle_stereo_pure_downmix_subframe(ch6, &d->monitor.frame_buf[off]);
        }
    }

    /* Step D: EP Execution (d->ep.dsp) */
    if (d->is_5_1_active && ep_enabled) {
        if (lle_dsp && g_config.audio.dolby_digital_ac3) {
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                int sample_idx = (off + i) * 2;
                /* Pair 0 (FL / FR): offset 0x0000 */
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 0 * 0x0200 + sample_idx,
                                 float_to_24b(mixbins[0][i]));
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 0 * 0x0200 + sample_idx + 1,
                                 float_to_24b(mixbins[1][i]));
                /* Pair 1 (FC / LFE): offset 0x0200 */
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 1 * 0x0200 + sample_idx,
                                 float_to_24b(mixbins[2][i]));
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 1 * 0x0200 + sample_idx + 1,
                                 float_to_24b(mixbins[3][i]));
                /* Pair 2 (RL / RR): offset 0x0400 */
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 2 * 0x0200 + sample_idx,
                                 float_to_24b(mixbins[4][i]));
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 2 * 0x0200 + sample_idx + 1,
                                 float_to_24b(mixbins[5][i]));
            }
        }

        uint32_t reset_vec =
            dsp_read_memory(d->ep.dsp, 'P', 0x0000) & 0x00ffffff;
        if (reset_vec != 0 && reset_vec != 0x00cacaca) {
            static bool detected = false;
            if (!detected) {
                fprintf(stderr,
                        "[EP LITMUS] Guest DMA Detected! Reset vector P:0x0000 = 0x%06X (PC: 0x%06X)\n",
                        reset_vec, dsp_get_pc(d->ep.dsp));
                detected = true;
            }

            dsp_start_frame(d->ep.dsp);
            d->ep.dsp->hsr |= DSP_HSR_HRDF;
            int cycle_budget = EP_SUBFRAME_CYCLES;
            dsp_set_cycle_count(d->ep.dsp, 0);
            dsp_set_halt_requested(d->ep.dsp, false);

            while (cycle_budget > 0 && !dsp_get_halt_requested(d->ep.dsp)) {
                int step_chunk = (cycle_budget > 1000) ? 1000 : cycle_budget;
                dsp_run(d->ep.dsp, step_chunk);
                cycle_budget -= step_chunk;
            }
            g_dbg.ep.cycles = dsp_get_cycle_count(d->ep.dsp);
        }
    }
}

void mcpx_apu_dsp_reset(MCPXAPUState *d)
{
    (void)d;
    ep_lfe_filter_reset();
}

void mcpx_apu_dsp_init(MCPXAPUState *d)
{
    mcpx_apu_dsp_reset(d);
    d->gp.dsp = dsp_init(d, gp_scratch_rw, gp_fifo_rw, true);
    dsp_set_halt_requested(d->gp.dsp, false);
    dsp_set_cycle_count(d->gp.dsp, 0);

    d->ep.dsp = dsp_init(d, ep_scratch_rw, ep_fifo_rw, false);
    dsp_set_halt_requested(d->ep.dsp, false);
    dsp_set_cycle_count(d->ep.dsp, 0);
    dsp_bootstrap(d->ep.dsp);

    s_gp_handshake_subframes = 64;

    /* Until DSP is more performant, a switch to decide whether or not we should
     * use the full audio pipeline or not.
     */
    mcpx_apu_update_dsp_preference(d);
}
