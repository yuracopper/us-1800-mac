/*
 * TASCAM US-1800 Live Concert USB Audio Hardware Engine (Apple Silicon ARM64)
 * Directly drives physical USB 2.0 endpoints and connects to CoreAudio HAL
 * via lock-free high-speed shared memory for live DAW mixing.
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/usb/USBSpec.h>
#include <IOKit/IOMessage.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <math.h>
#include <fcntl.h>
#include <sys/mman.h>
#include "tascam_shm.h"

#define USB_VID_TASCAM               0x0644
#define USB_PID_TASCAM_US1800        0x8030

#define RT_D2H_VENDOR_DEV            0xc0
#define RT_H2D_VENDOR_DEV            0x40
#define RT_H2D_CLASS_EP              0x22
#define RT_D2H_CLASS_EP              0xa2

#define UAC_SET_CUR                  0x01
#define UAC_GET_CUR                  0x81
#define UAC_SAMPLING_FREQ_CONTROL    0x0100

#define VENDOR_REQ_POWER_CONTROL     0x00
#define VENDOR_REQ_REGISTER_WRITE    0x41
#define VENDOR_REQ_MODE_CONTROL      0x49
#define VENDOR_REQ_FIRMWARE_READ     0x56

#define MODE_VAL_HANDSHAKE_READ      0x0000
#define MODE_VAL_WAKE_UP             0x000d
#define MODE_VAL_CONFIG              0x0010
#define MODE_VAL_STREAM_START_US1800 0x0032
#define MODE_VAL_STREAM_STOP_US1800  0x0036
#define MODE_VAL_DEEP_SLEEP          0x0044

#define REG_ADDR_INIT_0D             0x0d04
#define REG_ADDR_INIT_0E             0x0e00
#define REG_ADDR_INIT_0F             0x0f00
#define REG_ADDR_RATE_44100          0x1000
#define REG_ADDR_RATE_48000          0x1002
#define REG_ADDR_RATE_88200          0x1008
#define REG_ADDR_RATE_96000          0x100a
#define REG_ADDR_INIT_11             0x110b

#define REG_VAL_ENABLE               0x0101

#define EP_PLAYBACK_FEEDBACK         0x81
#define EP_AUDIO_OUT                 0x02
#define EP_AUDIO_IN                  0x86

#define NUM_PLAYBACK_XFERS   8
#define ISOC_FRAMES_PER_XFER 8
#define MAX_FRAMES_PER_PKT   24
#define PLAYBACK_CHANNELS    4
#define BYTES_PER_SAMPLE     3
#define PLAYBACK_FRAME_SIZE  (PLAYBACK_CHANNELS * BYTES_PER_SAMPLE)

#define CAPTURE_CHANNELS     16
#define CAPTURE_FRAME_SIZE   (CAPTURE_CHANNELS * BYTES_PER_SAMPLE)
#define NUM_CAPTURE_BUFS     4
#define CAPTURE_BUF_SIZE     2048

static volatile int g_running = 1;
static volatile int g_disconnected = 0;
static void on_sig(int s) { (void)s; g_running = 0; }

static inline bool is_usb_fatal_error(IOReturn res) {
    if (res == kIOReturnSuccess) return false;
    /* Isochronous timing & stall codes are non-fatal, recoverable in-flight: */
    if (res == (IOReturn)0xe00002ee) return false; /* isoc frame time passed */
    if (res == (IOReturn)0xe000404f) return false; /* pipe stall */
    if (res == (IOReturn)0xe000404c) return false; /* isoc over/underflow */
    if (res == (IOReturn)0xe00002eb) return false; /* aborted transfer */
    if (res == (IOReturn)0xe00002ed) return false; /* bulk NAK / transaction timeout */
    if (res == (IOReturn)0xe00002c2) return false; /* transient frame window miss (recoverable via resync) */
    if (res == (IOReturn)0xe00002e8) return false; /* data underrun */
    if (res == (IOReturn)0xe00002e7) return false; /* data overrun */

    /* Definite USB disconnect or destroyed device handles: */
    if (res == (IOReturn)0xe00002c0) return true;  /* kIOReturnNoDevice */
    if (res == (IOReturn)0xe00002d7) return true;  /* kIOReturnNotAttached */
    if (res == (IOReturn)0xe00002d5) return true;  /* kIOReturnOffline */
    if (res == (IOReturn)0xe00002bc) return true;  /* kIOReturnError */
    return false;
}

static IONotificationPortRef g_notify_port = NULL;
static io_object_t g_device_notification = 0;

static void on_device_notification(void *refCon, io_service_t service, natural_t messageType, void *messageArgument) {
    (void)refCon; (void)service; (void)messageArgument;
    if (messageType == kIOMessageServiceIsTerminated) {
        fprintf(stderr, "[!] IOKit kernel event: USB device detached!\n");
        g_disconnected = 1;
    }
}

static void set_realtime_priority(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    struct mach_timebase_info tb;
    mach_timebase_info(&tb);

    thread_time_constraint_policy_data_t policy;
    policy.period = (uint32_t)((5000000ULL * tb.denom) / tb.numer);      /* 5ms */
    policy.computation = (uint32_t)((3000000ULL * tb.denom) / tb.numer); /* 3ms budget */
    policy.constraint = (uint32_t)((4000000ULL * tb.denom) / tb.numer);  /* 4ms constraint */
    policy.preemptible = 1;

    thread_policy_set(
        mach_thread_self(),
        THREAD_TIME_CONSTRAINT_POLICY,
        (thread_policy_t)&policy,
        THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

static IOUSBDeviceInterface300 **g_dev = NULL;
static IOUSBInterfaceInterface300 **g_if0 = NULL;
static IOUSBInterfaceInterface300 **g_if1 = NULL;
static CFRunLoopSourceRef g_src0 = NULL;
static CFRunLoopSourceRef g_src1 = NULL;

static int g_pipe_out = -1;
static int g_pipe_bulk_in = -1;
static int g_pipe_fb = -1;

static int g_rate = 44100;
static _Atomic uint32_t g_freq_q16 = ((uint64_t)44100 << 16) / 8000;
static double g_fb_freq_q16_smooth = ((double)44100 * 65536.0) / 8000.0;
static uint32_t g_phase_accum = 0;
static bool g_feedback_synced = false;
static int g_fb_skip = 8;
static UInt64 g_next_isoc_frame = 0;

static void update_rate_accumulator_constants(int rate) {
    g_rate = rate;
    g_fb_freq_q16_smooth = ((double)rate * 65536.0) / 8000.0;
    atomic_store_explicit(&g_freq_q16, (uint32_t)(g_fb_freq_q16_smooth + 0.5), memory_order_relaxed);
    g_phase_accum = 0;
    g_feedback_synced = false;
    g_fb_skip = 8;
}

static TascamSharedBuffer *g_shm = NULL;

static bool s_buffering = true;
static uint32_t s_warmup_xfers = 0;
static uint32_t s_last_io_epoch = 0;
static uint32_t s_idle_count = 0;
static double   s_pb_frac = 0.0;
static double   s_pb_step = 1.0;
static double   s_pb_bias = 0.0;
static uint32_t s_drift_counter = 0;
static uint32_t s_window_min_avail = 999999;

static void reset_playback_sync_state(void) {
    s_buffering = true;
    s_warmup_xfers = 0;
    s_idle_count = 0;
    s_pb_frac = 0.0;
    s_pb_step = 1.0;
    s_pb_bias = 0.0;
    s_drift_counter = 0;
    s_window_min_avail = 999999;
}

/* Chime generator state */
static double g_chime_phase = 0.0;
static int g_chime_frames_left = 0;

/* Playback Transfers */
typedef struct {
    uint8_t *audio;
    IOUSBLowLatencyIsocFrame *frames;
    UInt64 start_frame;
    int idx;
} PlaybackXfer;

static PlaybackXfer g_pb_xfers[NUM_PLAYBACK_XFERS];
static uint8_t g_capture_bufs[NUM_CAPTURE_BUFS][CAPTURE_BUF_SIZE];

/* Feedback Transfers (EP 0x81) */
#define NUM_FB_XFERS 8
typedef struct {
    uint8_t *buf;
    IOUSBLowLatencyIsocFrame *frames;
    UInt64 start_frame;
    int idx;
} FbXfer;

static FbXfer g_fb_xfers[NUM_FB_XFERS];
static UInt64 g_fb_next_frame = 0;

static kern_return_t ctrl_msg(IOUSBDeviceInterface300 **dev,
                             uint8_t req, uint8_t rt, uint16_t val, uint16_t idx,
                             void *data, uint16_t len) {
    if (!dev) return kIOReturnNoDevice;
    IOUSBDevRequest r;
    memset(&r, 0, sizeof(r));
    r.bmRequestType = rt;
    r.bRequest = req;
    r.wValue = val;
    r.wIndex = idx;
    r.wLength = len;
    r.pData = data;
    return (*dev)->DeviceRequest(dev, &r);
}

static int us1800_configure_device_for_rate(int rate) {
    if (!g_dev) return -1;
    const uint8_t *payload_src;
    uint16_t rate_reg;
    static const uint8_t payload_44100[] = { 0x44, 0xac, 0x00 };
    static const uint8_t payload_48000[] = { 0x80, 0xbb, 0x00 };
    static const uint8_t payload_88200[] = { 0x88, 0x58, 0x01 };
    static const uint8_t payload_96000[] = { 0x00, 0x77, 0x01 };

    switch (rate) {
        case 44100: payload_src = payload_44100; rate_reg = REG_ADDR_RATE_44100; break;
        case 48000: payload_src = payload_48000; rate_reg = REG_ADDR_RATE_48000; break;
        case 88200: payload_src = payload_88200; rate_reg = REG_ADDR_RATE_88200; break;
        case 96000: payload_src = payload_96000; rate_reg = REG_ADDR_RATE_96000; break;
        default: return -1;
    }

    uint8_t payload[3];
    memcpy(payload, payload_src, 3);

    // 0. Stop streaming if running
    ctrl_msg(g_dev, VENDOR_REQ_MODE_CONTROL, RT_H2D_VENDOR_DEV, MODE_VAL_STREAM_STOP_US1800, 0, NULL, 0);
    usleep(15000);

    // 1. Enter Config Mode
    ctrl_msg(g_dev, VENDOR_REQ_MODE_CONTROL, RT_H2D_VENDOR_DEV, MODE_VAL_CONFIG, 0x0002, NULL, 0);

    // 2. Set UAC Sampling Frequency for EP 0x86 (Audio In) and EP 0x02 (Audio Out)
    ctrl_msg(g_dev, UAC_SET_CUR, RT_H2D_CLASS_EP, UAC_SAMPLING_FREQ_CONTROL, EP_AUDIO_IN, payload, 3);
    ctrl_msg(g_dev, UAC_SET_CUR, RT_H2D_CLASS_EP, UAC_SAMPLING_FREQ_CONTROL, EP_AUDIO_OUT, payload, 3);

    // 3. Register read 0x0d00
    uint8_t scratch[16] = {0};
    ctrl_msg(g_dev, VENDOR_REQ_REGISTER_WRITE, RT_D2H_VENDOR_DEV, 0x0d00, REG_VAL_ENABLE, scratch, 5);

    // 4. Hardware registers
    const uint16_t regs[] = {
        REG_ADDR_INIT_0D, REG_ADDR_INIT_0E, REG_ADDR_INIT_0F, rate_reg, REG_ADDR_INIT_11
    };
    for (int i = 0; i < 5; i++) {
        ctrl_msg(g_dev, VENDOR_REQ_REGISTER_WRITE, RT_H2D_VENDOR_DEV, regs[i], REG_VAL_ENABLE, NULL, 0);
    }

    // 5. Verify Sampling Frequency
    memset(scratch, 0, sizeof(scratch));
    ctrl_msg(g_dev, UAC_GET_CUR, RT_D2H_CLASS_EP, UAC_SAMPLING_FREQ_CONTROL, EP_AUDIO_IN, scratch, 3);

    // 6. Handshake read
    ctrl_msg(g_dev, VENDOR_REQ_MODE_CONTROL, RT_D2H_VENDOR_DEV, MODE_VAL_HANDSHAKE_READ, 0, scratch, 1);

    // 7. Start streaming on hardware
    ctrl_msg(g_dev, VENDOR_REQ_MODE_CONTROL, RT_H2D_VENDOR_DEV, MODE_VAL_STREAM_START_US1800, 0, NULL, 0);
    return 0;
}

/* Verified Bit Deinterleaver for Capture (64 bytes raw -> 16 channels, Float32) */
static void decode_capture_chunk(const uint8_t *src_64, float *dst_f32, int num_frames) {
    const float scale = 1.0f / 8388607.0f;
    for (int f = 0; f < num_frames; f++) {
        const uint8_t *src_even = src_64 + (f * 64);
        const uint8_t *src_odd  = src_64 + (f * 64) + 32;
        uint32_t ch[16] = {0};

        /* Even channels 0, 2, 4, 6, 8, 10, 12, 14 */
        for (int i = 0; i < 24; i++) {
            uint8_t v14 = src_even[i];
            ch[0]  = (ch[0]  << 1) | (v14 & 0x01);
            ch[2]  = (ch[2]  << 1) | ((v14 >> 1) & 0x01);
            ch[4]  = (ch[4]  << 1) | ((v14 >> 2) & 0x01);
            ch[6]  = (ch[6]  << 1) | ((v14 >> 3) & 0x01);
            ch[8]  = (ch[8]  << 1) | ((v14 >> 4) & 0x01);
            ch[10] = (ch[10] << 1) | ((v14 >> 5) & 0x01);
            ch[12] = (ch[12] << 1) | ((v14 >> 6) & 0x01);
            ch[14] = (ch[14] << 1) | ((v14 >> 7) & 0x01);
        }

        /* Odd channels 1, 3, 5, 7, 9, 11, 13, 15 */
        for (int i = 0; i < 24; i++) {
            uint8_t v24 = src_odd[i];
            ch[1]  = (ch[1]  << 1) | (v24 & 0x01);
            ch[3]  = (ch[3]  << 1) | ((v24 >> 1) & 0x01);
            ch[5]  = (ch[5]  << 1) | ((v24 >> 2) & 0x01);
            ch[7]  = (ch[7]  << 1) | ((v24 >> 3) & 0x01);
            ch[9]  = (ch[9]  << 1) | ((v24 >> 4) & 0x01);
            ch[11] = (ch[11] << 1) | ((v24 >> 5) & 0x01);
            ch[13] = (ch[13] << 1) | ((v24 >> 6) & 0x01);
            ch[15] = (ch[15] << 1) | ((v24 >> 7) & 0x01);
        }

        float *d = dst_f32 + (f * CAPTURE_CHANNELS);
        for (int k = 0; k < 16; k++) {
            uint32_t u = ch[k];
            if (u & 0x800000u) u |= 0xFF000000u;
            d[k] = (float)((int32_t)u) * scale;
        }
    }
}

static void queue_bulk_read(int buf_idx);

static void on_bulk_complete(void *refCon, IOReturn result, void *arg0) {
    int buf_idx = (int)(intptr_t)refCon;
    UInt32 bytes = (UInt32)(uintptr_t)arg0;

    if (is_usb_fatal_error(result)) {
        fprintf(stderr, "[!] on_bulk_complete fatal error: 0x%08x\n", result);
        g_disconnected = 1;
        return;
    }

    if (result == (IOReturn)0xe000404f && g_if1) {
        (*g_if1)->ClearPipeStallBothEnds(g_if1, g_pipe_bulk_in);
    }

    if (result == kIOReturnSuccess && bytes >= 64 && g_shm) {
        int frames = bytes / 64;
        float f32_tmp[64 * 16];
        decode_capture_chunk(g_capture_bufs[buf_idx], f32_tmp, frames);

        uint32_t wr = atomic_load_explicit(&g_shm->cap_wr, memory_order_relaxed);
        float peak[16] = {0};

        for (int f = 0; f < frames; f++) {
            uint32_t slot = (wr + f) & TASCAM_RING_MASK;
            float *dst = &g_shm->cap_ring[slot * TASCAM_IN_CHANNELS];
            const float *src = &f32_tmp[f * TASCAM_IN_CHANNELS];
            for (int c = 0; c < 16; c++) {
                dst[c] = src[c];
                float abs_v = fabsf(src[c]);
                if (abs_v > peak[c]) peak[c] = abs_v;
            }
        }
        atomic_store_explicit(&g_shm->cap_wr, (wr + frames) & TASCAM_RING_MASK, memory_order_release);

        for (int c = 0; c < 16; c++) {
            if (peak[c] > g_shm->in_peak[c]) {
                g_shm->in_peak[c] = peak[c];
            } else {
                g_shm->in_peak[c] *= 0.999f;
            }
        }
        atomic_fetch_add_explicit(&g_shm->engine_heartbeat, 1, memory_order_relaxed);
    }

    if (g_running && !g_disconnected && g_if1) {
        queue_bulk_read(buf_idx);
    }
}

static void queue_bulk_read(int buf_idx) {
    if (!g_if1 || g_pipe_bulk_in < 0 || g_disconnected || !g_running) return;
    kern_return_t kr = (*g_if1)->ReadPipeAsync(
        g_if1, g_pipe_bulk_in, g_capture_bufs[buf_idx], CAPTURE_BUF_SIZE,
        on_bulk_complete, (void *)(intptr_t)buf_idx);
    if (kr != kIOReturnSuccess) {
        if (is_usb_fatal_error(kr)) {
            fprintf(stderr, "[!] queue_bulk_read fatal error: 0x%08x\n", kr);
            g_disconnected = 1;
            return;
        }
        if (kr == (kern_return_t)0xe000404f && g_if1) {
            (*g_if1)->ClearPipeStallBothEnds(g_if1, g_pipe_bulk_in);
        }
        kr = (*g_if1)->ReadPipeAsync(
            g_if1, g_pipe_bulk_in, g_capture_bufs[buf_idx], CAPTURE_BUF_SIZE,
            on_bulk_complete, (void *)(intptr_t)buf_idx);
        if (kr != kIOReturnSuccess && is_usb_fatal_error(kr)) {
            fprintf(stderr, "[!] queue_bulk_read retry fatal error: 0x%08x\n", kr);
            g_disconnected = 1;
        }
    }
}

static void resync_playback_force(int extra_ahead) {
    if (!g_if0) return;
    UInt64 f = 0;
    AbsoluteTime t;
    (*g_if0)->GetBusFrameNumber(g_if0, &f, &t);
    g_next_isoc_frame = f + (UInt64)(4 + extra_ahead);
}

static void resync_playback(void) {
    if (!g_if0) return;
    UInt64 f = 0;
    AbsoluteTime t;
    (*g_if0)->GetBusFrameNumber(g_if0, &f, &t);
    if (g_next_isoc_frame < f + 3 || g_next_isoc_frame > f + 28) {
        g_next_isoc_frame = f + 4;
    }
}

static void resync_fb_force(int extra_ahead) {
    if (!g_if1) return;
    UInt64 f = 0;
    AbsoluteTime t;
    (*g_if1)->GetBusFrameNumber(g_if1, &f, &t);
    g_fb_next_frame = f + (UInt64)(4 + extra_ahead);
}

static void resync_fb(void) {
    if (!g_if1) return;
    UInt64 f = 0;
    AbsoluteTime t;
    (*g_if1)->GetBusFrameNumber(g_if1, &f, &t);
    if (g_fb_next_frame < f + 3 || g_fb_next_frame > f + 24) {
        g_fb_next_frame = f + 4;
    }
}

static void on_fb_complete(void *refCon, IOReturn result, void *arg0);

static void submit_fb(FbXfer *x) {
    if (!g_if1 || g_disconnected || !g_running || g_pipe_fb <= 0) return;
    for (int attempt = 0; attempt < 3; attempt++) {
        x->frames[0].frStatus = 0;
        x->frames[0].frReqCount = 3;
        x->frames[0].frActCount = 0;
        x->frames[0].frTimeStamp.hi = 0;
        x->frames[0].frTimeStamp.lo = 0;

        if (attempt > 0) {
            resync_fb_force(attempt * 2);
        }
        x->start_frame = g_fb_next_frame;
        g_fb_next_frame += 1;

        kern_return_t kr = (*g_if1)->LowLatencyReadIsochPipeAsync(
            g_if1, g_pipe_fb, x->buf, x->start_frame,
            1, 1, x->frames, on_fb_complete, x);
        if (kr == kIOReturnSuccess) return;
        if (is_usb_fatal_error(kr)) {
            fprintf(stderr, "[!] submit_fb%s fatal error: 0x%08x\n",
                    (attempt > 0) ? " retry" : "", kr);
            g_disconnected = 1;
            return;
        }
    }
}

static void on_fb_complete(void *refCon, IOReturn result, void *arg0) {
    (void)arg0;
    FbXfer *x = (FbXfer *)refCon;
    if (is_usb_fatal_error(result)) {
        fprintf(stderr, "[!] on_fb_complete fatal error: 0x%08x\n", result);
        g_disconnected = 1;
        return;
    }
    if (result == kIOReturnSuccess && x->frames) {
        if (x->frames[0].frStatus == kIOReturnSuccess && x->frames[0].frActCount >= 3) {
            uint8_t *d = x->buf;
            static uint32_t s_fb_log = 0;
            if (s_fb_log++ % 1000 == 0) {
                fprintf(stderr, "[FB] Hardware feedback report: [%u, %u, %u] -> freq_q16=%u (synced=%d)\n",
                        d[0], d[1], d[2], atomic_load_explicit(&g_freq_q16, memory_order_relaxed), (int)g_feedback_synced);
            }
            if (g_fb_skip > 0) {
                g_fb_skip--;
            } else {
                uint32_t sum_frames_3ms = (uint32_t)d[0] + (uint32_t)d[1] + (uint32_t)d[2];
                uint32_t expected_nominal = (uint32_t)((g_rate * 3 + 500) / 1000);
                if (sum_frames_3ms + 6 >= expected_nominal && sum_frames_3ms <= expected_nominal + 6) {
                    /* Floating-point smoothed PLL prevents integer truncation downward bias */
                    double target_freq_q16 = ((double)sum_frames_3ms * 65536.0) / 24.0;
                    g_fb_freq_q16_smooth = g_fb_freq_q16_smooth * (63.0 / 64.0) + target_freq_q16 * (1.0 / 64.0);
                    atomic_store_explicit(&g_freq_q16, (uint32_t)(g_fb_freq_q16_smooth + 0.5), memory_order_relaxed);
                    g_feedback_synced = true;
                }
            }
        }
    } else if (result == (IOReturn)0xe00002ee || result == (IOReturn)0xe00002eb ||
               result == (IOReturn)0xe000404c || result == (IOReturn)0xe00002c2) {
        resync_fb();
    }
    if (g_running && !g_disconnected && g_if1 && g_pipe_fb > 0) {
        submit_fb(x);
    }
}

static void submit_playback(PlaybackXfer *x);

static void on_pb_complete(void *ref, IOReturn result, void *arg0) {
    (void)arg0;
    PlaybackXfer *x = (PlaybackXfer *)ref;

    if (is_usb_fatal_error(result)) {
        fprintf(stderr, "[!] on_pb_complete fatal error: 0x%08x\n", result);
        g_disconnected = 1;
        return;
    }

    if (result == (IOReturn)0xe000404f && g_if0) {
        (*g_if0)->ClearPipeStallBothEnds(g_if0, g_pipe_out);
    }

    if (result == (IOReturn)0xe00002ee || result == (IOReturn)0xe00002eb ||
        result == (IOReturn)0xe000404c || result == (IOReturn)0xe00002c2) {
        resync_playback();
    } else if (result != kIOReturnSuccess) {
        static uint32_t s_err_count = 0;
        if (s_err_count++ < 20) {
            fprintf(stderr, "[!] on_pb_complete result error: 0x%x\n", result);
        }
    }

    for (int i = 0; i < ISOC_FRAMES_PER_XFER; i++) {
        if (x->frames[i].frStatus != kIOReturnSuccess && x->frames[i].frStatus != (IOReturn)0xe00002ee) {
            static uint32_t s_fr_err = 0;
            if (s_fr_err++ < 20) {
                fprintf(stderr, "[!] frame[%d] status error: 0x%x req=%u act=%u\n",
                        i, x->frames[i].frStatus, x->frames[i].frReqCount, x->frames[i].frActCount);
            }
        }
    }

    if (g_running && !g_disconnected && g_if0) {
        submit_playback(x);
    }
}

static void submit_playback(PlaybackXfer *x) {
    if (!g_if0 || g_disconnected || !g_running) return;

    uint32_t cur_freq_q16 = atomic_load_explicit(&g_freq_q16, memory_order_relaxed);
    int total_bytes = 0;
    for (int i = 0; i < ISOC_FRAMES_PER_XFER; i++) {
        g_phase_accum += cur_freq_q16;
        int frames = (int)(g_phase_accum >> 16);
        g_phase_accum &= 0xFFFF;

        if (frames > MAX_FRAMES_PER_PKT) frames = MAX_FRAMES_PER_PKT;

        int pkt_bytes = frames * PLAYBACK_FRAME_SIZE;
        x->frames[i].frStatus = 0;
        x->frames[i].frReqCount = pkt_bytes;
        x->frames[i].frActCount = 0;
        x->frames[i].frTimeStamp.hi = 0;
        x->frames[i].frTimeStamp.lo = 0;
        total_bytes += pkt_bytes;
    }

    int req_frames = total_bytes / PLAYBACK_FRAME_SIZE;

    /* Check if chime test tone is triggered */
    if (g_shm && atomic_load_explicit(&g_shm->cmd_chime_test, memory_order_relaxed)) {
        atomic_store_explicit(&g_shm->cmd_chime_test, 0, memory_order_relaxed);
        g_chime_frames_left = g_rate * 2; /* 2 seconds of test tone */
        g_chime_phase = 0.0;
        reset_playback_sync_state();
    }

    if (g_chime_frames_left > 0) {
        /* Generate cycling test chime directly into output */
        for (int f = 0; f < req_frames; f++) {
            double sec = g_chime_phase / (double)g_rate;
            int step = (int)(fmod(sec, 2.0) / 0.5);
            double freq = 440.0;
            int active_ch = 0;
            if (step == 0) { freq = 440.00; active_ch = 0; }      /* A4  (Ch 1 / L) */
            else if (step == 1) { freq = 554.37; active_ch = 1; } /* C#5 (Ch 2 / R) */
            else if (step == 2) { freq = 659.25; active_ch = 2; } /* E5  (Ch 3) */
            else if (step == 3) { freq = 880.00; active_ch = 3; } /* A5  (Ch 4) */

            double s = sin(2.0 * M_PI * freq * g_chime_phase / (double)g_rate) * 0.15;
            g_chime_phase += 1.0;
            int32_t v = (int32_t)(s * 8388607.0);

            uint8_t *dst = x->audio + (f * PLAYBACK_FRAME_SIZE);
            for (int c = 0; c < 4; c++) {
                int32_t ch_val = (c == active_ch || active_ch < 0) ? v : 0;
                dst[c * 3 + 0] = (uint8_t)(ch_val & 0xFF);
                dst[c * 3 + 1] = (uint8_t)((ch_val >> 8) & 0xFF);
                dst[c * 3 + 2] = (uint8_t)((ch_val >> 16) & 0xFF);
            }
        }
        g_chime_frames_left -= req_frames;
        for (int c = 0; c < 4; c++) g_shm->out_peak[c] = 0.15f;
    } else if (g_shm) {
        uint32_t wr = atomic_load_explicit(&g_shm->pb_wr, memory_order_acquire);
        uint32_t rd = atomic_load_explicit(&g_shm->pb_rd, memory_order_relaxed);
        uint32_t hal_running = atomic_load_explicit(&g_shm->hal_io_running, memory_order_acquire);
        uint32_t cur_epoch = atomic_load_explicit(&g_shm->hal_io_epoch, memory_order_acquire);

        if (cur_epoch != s_last_io_epoch) {
            s_last_io_epoch = cur_epoch;
            rd = wr;
            atomic_store_explicit(&g_shm->pb_rd, rd, memory_order_release);
            reset_playback_sync_state();
        }

        uint32_t avail = (wr - rd) & TASCAM_RING_MASK;

        uint32_t io_buf = atomic_load_explicit(&g_shm->hal_io_buffer_frames, memory_order_relaxed);
        if (io_buf < 16 || io_buf > 2048) {
            io_buf = atomic_load_explicit(&g_shm->buffer_frame_size, memory_order_relaxed);
        }
        if (io_buf < 16) io_buf = 16;
        if (io_buf > 2048) io_buf = 2048;

        uint32_t mode = atomic_load_explicit(&g_shm->latency_mode, memory_order_relaxed);
        uint32_t target_floor;
        if (mode == TASCAM_MODE_LOW_LATENCY) {
            target_floor = 88;   /* ~2.0ms standing trough before next CoreAudio WriteMix */
        } else if (mode == TASCAM_MODE_BALANCED) {
            target_floor = 176;  /* ~4.0ms */
        } else {
            target_floor = 384;  /* ~8.7ms */
        }

        const char *env_cushion = getenv("TASCAM_CUSHION_FRAMES");
        if (env_cushion && atoi(env_cushion) > 0) {
            target_floor = (uint32_t)atoi(env_cushion);
        }

        /* Underrun check: if rd has overtaken wr, avail is near 32768 */
        if (avail > 32000) {
            avail = 0;
            rd = wr;
            atomic_store_explicit(&g_shm->pb_rd, rd, memory_order_release);
        }

        if (avail == 0) {
            /* Output silence on momentary starvation or stopped HAL stream */
            memset(x->audio, 0, total_bytes);
            for (int c = 0; c < 4; c++) g_shm->out_peak[c] *= 0.995f;
            s_warmup_xfers = 0;
            s_idle_count++;
            if ((hal_running == 0 && s_idle_count >= 10) || s_idle_count >= 150) {
                reset_playback_sync_state();
                rd = wr;
                atomic_store_explicit(&g_shm->pb_rd, rd, memory_order_release);
            }
        } else {
            s_idle_count = 0;

            /* While buffering after silence/StartIO, pre-fill target_floor before unmuting */
            if (s_buffering) {
                s_warmup_xfers++;
                if (avail < target_floor || s_warmup_xfers < 2) {
                    memset(x->audio, 0, total_bytes);
                    for (int c = 0; c < 4; c++) g_shm->out_peak[c] *= 0.995f;
                } else {
                    /* Trim excess CoreAudio startup pre-roll silently before unmuting */
                    uint32_t max_start = target_floor + io_buf + 128;
                    if (avail > max_start && avail <= 32000) {
                        uint32_t start_keep = target_floor + io_buf;
                        rd = (wr - start_keep) & TASCAM_RING_MASK;
                        avail = start_keep;
                        atomic_store_explicit(&g_shm->pb_rd, rd, memory_order_release);
                    }
                    s_buffering = false;
                    s_pb_frac = 0.0;
                    s_pb_step = 1.0;
                    s_drift_counter = 0;
                    s_window_min_avail = avail;
                }
            }

            if (!s_buffering && avail > 0) {
                float peak[4] = {0};
                uint32_t written_frames = 0;
                uint32_t consumed = 0;
                bool use_exact = (s_pb_step == 1.0 && s_pb_frac == 0.0);

                if (use_exact) {
                    int frames_to_read = (avail < (uint32_t)req_frames) ? (int)avail : req_frames;
                    for (int f = 0; f < frames_to_read; f++) {
                        uint32_t slot = (rd + f) & TASCAM_RING_MASK;
                        const float *src = &g_shm->pb_ring[slot * TASCAM_OUT_CHANNELS];
                        uint8_t *dst = x->audio + (f * PLAYBACK_FRAME_SIZE);
                        for (int c = 0; c < 4; c++) {
                            float val = src[c];
                            if (val > 1.0f) val = 1.0f;
                            if (val < -1.0f) val = -1.0f;
                            int32_t s24 = (int32_t)(val * 8388607.0f);
                            dst[c * 3 + 0] = (uint8_t)(s24 & 0xFF);
                            dst[c * 3 + 1] = (uint8_t)((s24 >> 8) & 0xFF);
                            dst[c * 3 + 2] = (uint8_t)((s24 >> 16) & 0xFF);
                            float abs_v = fabsf(val);
                            if (abs_v > peak[c]) peak[c] = abs_v;
                        }
                    }
                    written_frames = (uint32_t)frames_to_read;
                    consumed = (uint32_t)frames_to_read;
                } else {
                    for (int f = 0; f < req_frames; f++) {
                        double pos = s_pb_frac + (double)f * s_pb_step;
                        uint32_t idx0 = (uint32_t)pos;
                        if (idx0 >= avail) break;
                        float frac = (float)(pos - (double)idx0);
                        uint32_t s0 = (rd + idx0) & TASCAM_RING_MASK;
                        uint32_t s1 = (idx0 + 1 < avail) ? ((rd + idx0 + 1) & TASCAM_RING_MASK) : s0;
                        const float *p0 = &g_shm->pb_ring[s0 * TASCAM_OUT_CHANNELS];
                        const float *p1 = &g_shm->pb_ring[s1 * TASCAM_OUT_CHANNELS];
                        uint8_t *dst = x->audio + (f * PLAYBACK_FRAME_SIZE);
                        for (int c = 0; c < 4; c++) {
                            float val = p0[c] + frac * (p1[c] - p0[c]);
                            if (val > 1.0f) val = 1.0f;
                            if (val < -1.0f) val = -1.0f;
                            int32_t s24 = (int32_t)(val * 8388607.0f);
                            dst[c * 3 + 0] = (uint8_t)(s24 & 0xFF);
                            dst[c * 3 + 1] = (uint8_t)((s24 >> 8) & 0xFF);
                            dst[c * 3 + 2] = (uint8_t)((s24 >> 16) & 0xFF);
                            float abs_v = fabsf(val);
                            if (abs_v > peak[c]) peak[c] = abs_v;
                        }
                        written_frames++;
                    }
                    if ((int)written_frames == req_frames) {
                        double end_pos = s_pb_frac + (double)req_frames * s_pb_step;
                        consumed = (uint32_t)end_pos;
                        if (consumed >= avail) {
                            consumed = avail;
                            s_pb_frac = 0.0;
                        } else {
                            s_pb_frac = end_pos - (double)consumed;
                        }
                    } else {
                        consumed = avail;
                        s_pb_frac = 0.0;
                    }
                }

                /* If momentarily short on frames, smoothly fade out tail to eliminate clicks */
                if ((int)written_frames < req_frames) {
                    int wt = (int)written_frames;
                    int fade_len = (wt < 16) ? wt : 16;
                    for (int i = 0; i < fade_len; i++) {
                        int f = (wt - fade_len) + i;
                        float gain = (float)(fade_len - 1 - i) / (float)fade_len;
                        uint8_t *p = x->audio + (f * PLAYBACK_FRAME_SIZE);
                        for (int c = 0; c < 4; c++) {
                            int32_t s = (int32_t)(p[c*3+0] | (p[c*3+1] << 8) | (p[c*3+2] << 16));
                            if (s & 0x800000) s |= 0xFF000000;
                            s = (int32_t)(s * gain);
                            p[c*3+0] = (uint8_t)(s & 0xFF);
                            p[c*3+1] = (uint8_t)((s >> 8) & 0xFF);
                            p[c*3+2] = (uint8_t)((s >> 16) & 0xFF);
                        }
                    }
                    memset(x->audio + (wt * PLAYBACK_FRAME_SIZE), 0,
                           (req_frames - wt) * PLAYBACK_FRAME_SIZE);
                }

                rd = (rd + consumed) & TASCAM_RING_MASK;
                uint32_t rem = (avail >= consumed) ? (avail - consumed) : 0;

                /* Windowed trough ASRC servo (~150ms window spans >=3 CoreAudio cycles even at 2048).
                   Pins pb_ring floor at target_floor smoothly with zero sample drops or clicks. */
                if (rem < s_window_min_avail) s_window_min_avail = rem;
                if (++s_drift_counter >= 150) {
                    s_drift_counter = 0;
                    if (s_window_min_avail > target_floor + 512 && s_window_min_avail < 32000) {
                        rd = (wr - (target_floor + 64)) & TASCAM_RING_MASK;
                        s_pb_frac = 0.0;
                        s_pb_step = 1.0;
                        s_pb_bias = 0.0;
                    } else if (s_window_min_avail < 32000) {
                        int32_t err = (int32_t)s_window_min_avail - (int32_t)target_floor;
                        double prop = 0.0;
                        if (err > 12 || err < -12) {
                            double norm_err = (double)err / (double)g_rate;
                            s_pb_bias += norm_err * 0.25;
                            if (s_pb_bias > 0.002) s_pb_bias = 0.002;
                            if (s_pb_bias < -0.002) s_pb_bias = -0.002;
                            prop = norm_err * 2.0;
                            if (prop > 0.003) prop = 0.003;
                            if (prop < -0.003) prop = -0.003;
                        }
                        double target_step = 1.0 + s_pb_bias + prop;
                        if (target_step > 1.004) target_step = 1.004;
                        if (target_step < 0.996) target_step = 0.996;
                        s_pb_step = s_pb_step * 0.5 + target_step * 0.5;
                        if (fabs(s_pb_step - 1.0) < 0.00003 && prop == 0.0 && fabs(s_pb_bias) < 0.00003) {
                            s_pb_step = 1.0;
                            if (s_pb_frac < 0.02 || s_pb_frac > 0.98) s_pb_frac = 0.0;
                        }
                    }
                    s_window_min_avail = 999999;
                }

                atomic_store_explicit(&g_shm->pb_rd, rd, memory_order_release);
                for (int c = 0; c < 4; c++) {
                    if (peak[c] > g_shm->out_peak[c]) {
                        g_shm->out_peak[c] = peak[c];
                    } else {
                        g_shm->out_peak[c] *= 0.998f;
                    }
                }
            }
        }
    } else {
        memset(x->audio, 0, total_bytes);
    }

    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {
            for (int i = 0; i < ISOC_FRAMES_PER_XFER; i++) {
                x->frames[i].frStatus = 0;
                x->frames[i].frActCount = 0;
            }
            resync_playback_force(attempt * 2);
        }
        x->start_frame = g_next_isoc_frame;
        g_next_isoc_frame += 1;

        kern_return_t kr = (*g_if0)->LowLatencyWriteIsochPipeAsync(
            g_if0, g_pipe_out, x->audio, x->start_frame,
            ISOC_FRAMES_PER_XFER, 1, x->frames, on_pb_complete, x);
        if (kr == kIOReturnSuccess) return;
        if (is_usb_fatal_error(kr)) {
            fprintf(stderr, "[!] submit_playback%s fatal error: 0x%08x\n",
                    (attempt > 0) ? " retry" : "", kr);
            g_disconnected = 1;
            return;
        }
        if (kr == (kern_return_t)0xe000404f && g_if0) {
            (*g_if0)->ClearPipeStallBothEnds(g_if0, g_pipe_out);
        }
    }
}

static void cleanup_hardware(void) {
    if (g_shm) {
        atomic_store(&g_shm->engine_running, 0);
        for (int c = 0; c < 4; c++) g_shm->out_peak[c] = 0.0f;
        for (int c = 0; c < 16; c++) g_shm->in_peak[c] = 0.0f;
    }

    if (g_dev) {
        ctrl_msg(g_dev, VENDOR_REQ_MODE_CONTROL, RT_H2D_VENDOR_DEV, MODE_VAL_STREAM_STOP_US1800, 0, NULL, 0);
    }

    if (g_src0) {
        CFRunLoopRemoveSource(CFRunLoopGetCurrent(), g_src0, kCFRunLoopDefaultMode);
        CFRelease(g_src0);
        g_src0 = NULL;
    }
    if (g_src1) {
        CFRunLoopRemoveSource(CFRunLoopGetCurrent(), g_src1, kCFRunLoopDefaultMode);
        CFRelease(g_src1);
        g_src1 = NULL;
    }

    if (g_if0) {
        for (int i = 0; i < NUM_PLAYBACK_XFERS; i++) {
            if (g_pb_xfers[i].audio) {
                (*g_if0)->LowLatencyDestroyBuffer(g_if0, g_pb_xfers[i].audio);
                g_pb_xfers[i].audio = NULL;
            }
            if (g_pb_xfers[i].frames) {
                (*g_if0)->LowLatencyDestroyBuffer(g_if0, g_pb_xfers[i].frames);
                g_pb_xfers[i].frames = NULL;
            }
        }
        (*g_if0)->USBInterfaceClose(g_if0);
        (*g_if0)->Release(g_if0);
        g_if0 = NULL;
    }

    if (g_if1) {
        for (int i = 0; i < NUM_FB_XFERS; i++) {
            if (g_fb_xfers[i].buf) {
                (*g_if1)->LowLatencyDestroyBuffer(g_if1, g_fb_xfers[i].buf);
                g_fb_xfers[i].buf = NULL;
            }
            if (g_fb_xfers[i].frames) {
                (*g_if1)->LowLatencyDestroyBuffer(g_if1, g_fb_xfers[i].frames);
                g_fb_xfers[i].frames = NULL;
            }
        }
        (*g_if1)->USBInterfaceClose(g_if1);
        (*g_if1)->Release(g_if1);
        g_if1 = NULL;
    }

    if (g_dev) {
        (*g_dev)->USBDeviceClose(g_dev);
        (*g_dev)->Release(g_dev);
        g_dev = NULL;
    }
    if (g_device_notification) {
        IOObjectRelease(g_device_notification);
        g_device_notification = 0;
    }
    g_pipe_out = -1;
    g_pipe_bulk_in = -1;
    g_pipe_fb = -1;
    g_next_isoc_frame = 0;
    g_fb_next_frame = 0;
    g_phase_accum = 0;
    g_feedback_synced = false;
    g_fb_skip = 8;
    reset_playback_sync_state();
    g_chime_frames_left = 0;
}

static bool try_init_hardware(void) {
    cleanup_hardware();

    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    int32_t vid = USB_VID_TASCAM, pid = USB_PID_TASCAM_US1800;
    CFNumberRef vr = CFNumberCreate(NULL, kCFNumberSInt32Type, &vid);
    CFNumberRef pr = CFNumberCreate(NULL, kCFNumberSInt32Type, &pid);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), vr);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), pr);
    CFRelease(vr); CFRelease(pr);

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (!svc) return false;

    if (!g_notify_port) {
        g_notify_port = IONotificationPortCreate(kIOMainPortDefault);
        CFRunLoopSourceRef rls = IONotificationPortGetRunLoopSource(g_notify_port);
        CFRunLoopAddSource(CFRunLoopGetCurrent(), rls, kCFRunLoopDefaultMode);
    }
    if (g_device_notification) {
        IOObjectRelease(g_device_notification);
        g_device_notification = 0;
    }
    IOServiceAddInterestNotification(
        g_notify_port,
        svc,
        kIOGeneralInterest,
        on_device_notification,
        NULL,
        &g_device_notification
    );

    IOCFPlugInInterface **plug = NULL;
    SInt32 score;
    IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID,
                                      kIOCFPlugInInterfaceID, &plug, &score);
    IOObjectRelease(svc);
    if (!plug) return false;

    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID300), (LPVOID *)&g_dev);
    (*plug)->Release(plug);
    if (!g_dev) return false;

    kern_return_t ok = (*g_dev)->USBDeviceOpen(g_dev);
    if (ok != kIOReturnSuccess) {
        ok = (*g_dev)->USBDeviceOpenSeize(g_dev);
    }
    if (ok != kIOReturnSuccess) {
        (*g_dev)->Release(g_dev);
        g_dev = NULL;
        return false;
    }

    (*g_dev)->SetConfiguration(g_dev, 1);
    usleep(50000);

    IOUSBFindInterfaceRequest req = {
        kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
        kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare
    };
    io_iterator_t iter;
    (*g_dev)->CreateInterfaceIterator(g_dev, &req, &iter);
    io_service_t isvc;
    int if_idx = 0;
    while ((isvc = IOIteratorNext(iter))) {
        IOCFPlugInInterface **iplug = NULL;
        IOCreatePlugInInterfaceForService(isvc, kIOUSBInterfaceUserClientTypeID,
                                          kIOCFPlugInInterfaceID, &iplug, &score);
        IOObjectRelease(isvc);
        if (iplug) {
            IOUSBInterfaceInterface300 **iface = NULL;
            (*iplug)->QueryInterface(iplug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), (LPVOID *)&iface);
            (*iplug)->Release(iplug);
            if (if_idx == 0) g_if0 = iface;
            else if (if_idx == 1) g_if1 = iface;
            else if (iface) { (*iface)->Release(iface); }
        }
        if_idx++;
    }
    IOObjectRelease(iter);

    if (!g_if0 || !g_if1) {
        cleanup_hardware();
        return false;
    }

    ok = (*g_if0)->USBInterfaceOpen(g_if0);
    if (ok != kIOReturnSuccess) {
        ok = (*g_if0)->USBInterfaceOpenSeize(g_if0);
    }
    if (ok != kIOReturnSuccess) {
        cleanup_hardware();
        return false;
    }

    ok = (*g_if1)->USBInterfaceOpen(g_if1);
    if (ok != kIOReturnSuccess) {
        ok = (*g_if1)->USBInterfaceOpenSeize(g_if1);
    }
    if (ok != kIOReturnSuccess) {
        cleanup_hardware();
        return false;
    }

    uint8_t fw_buf[16] = {0};
    ctrl_msg(g_dev, VENDOR_REQ_FIRMWARE_READ, RT_D2H_VENDOR_DEV, 0, 0, fw_buf, 15);
    fprintf(stderr, "[*] TASCAM US-1800 Firmware: %s\n", fw_buf + 4);

    (*g_if0)->SetAlternateInterface(g_if0, 1);
    (*g_if1)->SetAlternateInterface(g_if1, 1);

    uint8_t boot_state = 0;
    ctrl_msg(g_dev, VENDOR_REQ_MODE_CONTROL, RT_D2H_VENDOR_DEV, MODE_VAL_HANDSHAKE_READ, 0, &boot_state, 1);

    if (us1800_configure_device_for_rate(g_rate) < 0) {
        fprintf(stderr, "Error: Rate config failed for %d Hz\n", g_rate);
        cleanup_hardware();
        return false;
    }
    update_rate_accumulator_constants(g_rate);

    UInt8 n0, n1;
    (*g_if0)->GetNumEndpoints(g_if0, &n0);
    for (UInt8 p_num = 1; p_num <= n0; p_num++) {
        UInt8 dir, num, tt, interval;
        UInt16 maxPkt;
        (*g_if0)->GetPipeProperties(g_if0, p_num, &dir, &num, &tt, &maxPkt, &interval);
        if (dir == kUSBOut && tt == kUSBIsoc && num == 2) g_pipe_out = p_num;
    }

    (*g_if1)->GetNumEndpoints(g_if1, &n1);
    for (UInt8 p_num = 1; p_num <= n1; p_num++) {
        UInt8 dir, num, tt, interval;
        UInt16 maxPkt;
        (*g_if1)->GetPipeProperties(g_if1, p_num, &dir, &num, &tt, &maxPkt, &interval);
        if (dir == kUSBIn && tt == kUSBBulk && num == 6) g_pipe_bulk_in = p_num;
        if (dir == kUSBIn && tt == kUSBIsoc && num == 1) g_pipe_fb = p_num;
    }
    fprintf(stderr, "[*] USB Pipes: Out=%d, BulkIn=%d, FeedbackIn=%d\n", g_pipe_out, g_pipe_bulk_in, g_pipe_fb);

    (*g_if0)->CreateInterfaceAsyncEventSource(g_if0, &g_src0);
    (*g_if1)->CreateInterfaceAsyncEventSource(g_if1, &g_src1);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), g_src0, kCFRunLoopDefaultMode);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), g_src1, kCFRunLoopDefaultMode);

    /* Synchronize shared memory pointers so reconnect plays immediately without glitch */
    if (g_shm) {
        uint32_t wr = atomic_load_explicit(&g_shm->pb_wr, memory_order_relaxed);
        atomic_store_explicit(&g_shm->pb_rd, wr, memory_order_release);
        uint32_t cap_w = atomic_load_explicit(&g_shm->cap_wr, memory_order_relaxed);
        atomic_store_explicit(&g_shm->cap_rd, cap_w, memory_order_release);
        s_last_io_epoch = atomic_load_explicit(&g_shm->hal_io_epoch, memory_order_relaxed);
    }

    /* Setup Playback Low-Latency Transfers */
    int max_pkt = PLAYBACK_CHANNELS * BYTES_PER_SAMPLE * MAX_FRAMES_PER_PKT;
    UInt32 abuf_sz = ISOC_FRAMES_PER_XFER * max_pkt;
    UInt32 fbuf_sz = ISOC_FRAMES_PER_XFER * sizeof(IOUSBLowLatencyIsocFrame);

    for (int i = 0; i < NUM_PLAYBACK_XFERS; i++) {
        void *a = NULL, *f_ptr = NULL;
        (*g_if0)->LowLatencyCreateBuffer(g_if0, &a, abuf_sz, kUSBLowLatencyWriteBuffer);
        (*g_if0)->LowLatencyCreateBuffer(g_if0, &f_ptr, fbuf_sz, kUSBLowLatencyFrameListBuffer);
        g_pb_xfers[i].audio = (uint8_t *)a;
        g_pb_xfers[i].frames = (IOUSBLowLatencyIsocFrame *)f_ptr;
        g_pb_xfers[i].idx = i;
    }

    g_next_isoc_frame = 0;
    resync_playback();
    reset_playback_sync_state();

    for (int i = 0; i < NUM_PLAYBACK_XFERS; i++) {
        submit_playback(&g_pb_xfers[i]);
    }

    /* Setup Feedback Transfers */
    if (g_pipe_fb > 0) {
        for (int i = 0; i < NUM_FB_XFERS; i++) {
            void *a = NULL, *f_ptr = NULL;
            (*g_if1)->LowLatencyCreateBuffer(g_if1, &a, 64, kUSBLowLatencyReadBuffer);
            (*g_if1)->LowLatencyCreateBuffer(g_if1, &f_ptr, sizeof(IOUSBLowLatencyIsocFrame), kUSBLowLatencyFrameListBuffer);
            g_fb_xfers[i].buf = (uint8_t *)a;
            g_fb_xfers[i].frames = (IOUSBLowLatencyIsocFrame *)f_ptr;
            g_fb_xfers[i].idx = i;
        }
        g_fb_next_frame = 0;
        resync_fb();
        for (int i = 0; i < NUM_FB_XFERS; i++) {
            submit_fb(&g_fb_xfers[i]);
        }
    }

    /* Setup Capture Bulk Reads */
    for (int i = 0; i < NUM_CAPTURE_BUFS; i++) {
        queue_bulk_read(i);
    }

    if (g_shm) {
        atomic_store(&g_shm->engine_running, 1);
    }
    return true;
}

int main(int argc, char *argv[]) {
    (void)argc; (void)argv;
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    fprintf(stderr, "===================================================\n"
                    " TASCAM US-1800 Professional Live DAW Audio Engine \n"
                    " Apple Silicon M1/M2/M3 Native CoreAudio HAL Driver\n"
                    "===================================================\n");

    /* 1. Setup POSIX Shared Memory */
    int shm_fd = shm_open(TASCAM_SHM_NAME, O_RDWR | O_CREAT, 0666);
    if (shm_fd < 0) {
        fprintf(stderr, "Error: shm_open failed: %m\n");
        return 1;
    }
    ftruncate(shm_fd, sizeof(TascamSharedBuffer));
    void *p = mmap(NULL, sizeof(TascamSharedBuffer), PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "Error: mmap failed: %m\n");
        close(shm_fd);
        return 1;
    }
    close(shm_fd);

    int initial_mode = TASCAM_MODE_LOW_LATENCY;
    FILE *fp = fopen(TASCAM_CONF_PATH, "r");
    if (fp) {
        int m = -1;
        if (fscanf(fp, "%d", &m) == 1 && m >= 0 && m <= 2) {
            initial_mode = m;
        }
        fclose(fp);
    }

    g_shm = (TascamSharedBuffer *)p;
    if (g_shm->magic != TASCAM_SHM_MAGIC || g_shm->version != TASCAM_SHM_VERSION) {
        memset(g_shm, 0, sizeof(TascamSharedBuffer));
        g_shm->magic = TASCAM_SHM_MAGIC;
        g_shm->version = TASCAM_SHM_VERSION;
        atomic_store(&g_shm->sample_rate, 44100);
        atomic_store(&g_shm->buffer_frame_size, 128);
        atomic_store(&g_shm->latency_mode, initial_mode);
        g_shm->master_volume = 1.0f;
    }

    g_rate = 44100;
    atomic_store(&g_shm->sample_rate, 44100);
    fprintf(stderr, "[*] Target sample rate: %d Hz (Locked Reference Standard)\n", g_rate);

    /* 2. Set Mach Real-Time Audio Priority */
    set_realtime_priority();

    /* 3. Main Hardware Lifecycle Loop (with Hotplug Auto-Recovery) */
    while (g_running) {
        if (!g_dev) {
            if (!try_init_hardware()) {
                usleep(250000);
                continue;
            }
            fprintf(stderr, "[✓] TASCAM US-1800 Live Hardware Engine Running!\n"
                            "    16 Inputs / 4 Outputs Active at %d Hz\n"
                            "    Ready for low-latency live concert mixing!\n", g_rate);
        }

        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);

        /* Periodic health check: verify device is still physically enumerated */
        static int s_poll_counter = 0;
        if (g_dev && ++s_poll_counter >= 50) { /* every ~500ms */
            s_poll_counter = 0;
            USBDeviceAddress dev_addr = 0;
            kern_return_t kr = (*g_dev)->GetDeviceAddress(g_dev, &dev_addr);
            if (is_usb_fatal_error(kr)) {
                fprintf(stderr, "[!] Periodic health check: USB device detached (0x%08x)\n", kr);
                g_disconnected = 1;
            }
        }

        if (g_disconnected) {
            fprintf(stderr, "[!] USB connection lost! Cleaning up...\n");
            cleanup_hardware();
            g_disconnected = 0;
            usleep(250000);
            continue;
        }

        /* Mode persistence check: if mode changed, save to conf */
        static int s_last_saved_mode = -1;
        if (s_last_saved_mode == -1) s_last_saved_mode = initial_mode;
        int cur_mode = (int)atomic_load_explicit(&g_shm->latency_mode, memory_order_relaxed);
        if (cur_mode != s_last_saved_mode && cur_mode >= 0 && cur_mode <= 2) {
            FILE *wfp = fopen(TASCAM_CONF_PATH, "w");
            if (wfp) {
                fprintf(wfp, "%d\n", cur_mode);
                fclose(wfp);
            }
            s_last_saved_mode = cur_mode;
            fprintf(stderr, "[*] Latency mode switched to profile %d\n", cur_mode);
        }

        /* Ensure hardware and shared memory state are kept healthy */
        if (g_shm) {
            atomic_store(&g_shm->engine_running, (g_dev && !g_disconnected) ? 1 : 0);
            atomic_store(&g_shm->sample_rate, 44100);
            atomic_fetch_add_explicit(&g_shm->engine_heartbeat, 1, memory_order_relaxed);
        }
    }

    fprintf(stderr, "\nStopping live engine...\n");
    cleanup_hardware();
    if (g_shm) {
        atomic_store(&g_shm->engine_running, 0);
        munmap(g_shm, sizeof(TascamSharedBuffer));
    }
    fprintf(stderr, "Terminated cleanly.\n");
    return 0;
}
