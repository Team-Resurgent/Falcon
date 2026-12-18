// Falcon — OV519 MJPEG packetizer (continuous single-packet generator).
//
// Emits the pre-encoded MJPEG frames as an OV519 iso stream, ONE packet per call.
// Framing (from <scratchpad>/xcam/MJPEG_FRAME_FORMAT.md, matching gspca
// ov519_pkt_scan):
//   * Start-of-frame packet begins  FF FF FF 50  + a 16-byte header, then JPEG.
//   * Body packets carry raw JPEG continuation.
//   * End-of-frame packet begins    FF FF FF 51  (16-byte header); the consumer
//     publishes the accumulated frame and ignores this packet's payload.
//
// One packet per iso transfer (the caller submits the next in its completion
// callback) is what the real camera does and what actually works here: the host
// reads one 768-byte packet per full-speed frame, and each single-packet transfer
// completes SUCCESS. Submitting a whole 12-packet frame as one transfer errored on
// EVERY body (it overran the host's 8-packet iso buffer / the full-speed bus) and
// eventually crashed the controller path.
#include <string.h>
#include "ov519_emu.h"
#include "checkerboard_jpegs.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "sdkconfig.h"
#if defined(CONFIG_FALCON_LIVE_CAMERA)
#include "falcon_cam_live.h"
#endif

// Pacing: wait START_DELAY_US after SET_INTERFACE before the first frame, then
// stream frames back-to-back (FRAME_GAP_US = 0; raise it to lower the frame rate).
// A hold is implemented by simply NOT arming a transfer (zero-length iso packets
// crash the ESP32-S3 DWC2 DMA), the host sees a data underrun, which it accepts.
#define START_DELAY_US 500000
#define FRAME_GAP_US   0
static int64_t s_hold_until;

#define OV519_HDR_LEN   16

// NOTE: we used to emit ZERO-LENGTH iso packets between frames to pace ~30fps.
// That backfired in DMA mode: a 0-length iso IN transfer errors PERSISTENTLY on the
// ESP32-S3 dwc2, so the resend-on-error path latched onto one and froze the whole
// stream (ok/bytes stuck, err climbing) -> the app starved and crashed. Zero-length
// pacing packets are removed (set to 0). If frame cadence needs pacing later, do it
// via the SOF interrupt or non-zero filler, NOT 0-length packets.
#define PACE_IDLE_PACKETS  0

enum { PH_SOF = 0, PH_BODY = 1, PH_EOF = 2, PH_IDLE = 3 };

static uint32_t s_frame;     // index into the active frame set
static const cb_set_t *s_set = &cb_sets[1];   // active size (default 320x240)
static uint32_t s_off;       // byte offset within the current JPEG
static uint8_t  s_phase;     // PH_SOF / PH_BODY / PH_EOF / PH_IDLE
static uint32_t s_idle;      // idle packets remaining before the next frame
static bool     s_first;     // next packet is the initial "frame without data"
static bool s_phase_is_idle(void) { return s_phase == PH_IDLE; }

// Current frame being streamed: the live camera's newest JPEG when available,
// otherwise the pre-encoded test card.
static const uint8_t *s_cur_data;
static uint32_t       s_cur_len;
static bool           s_cur_live;

static void latch_frame(void) {
#if defined(CONFIG_FALCON_LIVE_CAMERA)
    if (s_cur_live) { falcon_live_release(); s_cur_live = false; }
    if (falcon_live_acquire(&s_cur_data, &s_cur_len)) { s_cur_live = true; return; }
#endif
    s_cur_data = s_set->frames[s_frame].data;
    s_cur_len  = s_set->frames[s_frame].len;
}

bool ov519_stream_hold(void) {
    return s_phase_is_idle() && esp_timer_get_time() < s_hold_until;
}

static void write_ov519_header(uint8_t *buf, uint8_t marker) {
    // Byte-exact OV519 SOF/EOF header from PCSX2's hardware-proven EyeToy
    // (webcam_handle_data_ov519): all zero EXCEPT byte [0x0A] = the format code,
    // 0x03 for JPEG. The minidriver reads [0x0A] to know the frame is JPEG; our old
    // header left it 0 (and stuffed seq/geometry into 4-9), so the app read frames
    // but never decoded them -> it hung before showing preview.
    for (int i = 0; i < OV519_HDR_LEN; i++) buf[i] = 0;
    buf[0] = 0xFF; buf[1] = 0xFF; buf[2] = 0xFF; buf[3] = marker;   // 0x50 SOF / 0x51 EOF
    // Format code. The Video Chat minidriver maps it to the decode type:
    // 0 -> 8bpp luma only, 1 -> 12bpp I420 (what the 320x240 I420 mode needs),
    // 3 -> 16bpp. 0x01 gives full-colour video.
    buf[0x0A] = 0x01;
}

// The host picks the camera's output size with bridge regs 0x10 (width/16) and
// 0x11 (height/8) before SET_INTERFACE: 160x120, 320x240 or 640x480. (176x144 and
// 352x288 reuse the 160/320 register values; the app scales those itself.)
static void select_set(void) {
    unsigned w = ov519_ctrl_reg(0x10) * 16u, h = ov519_ctrl_reg(0x11) * 8u;
    const cb_set_t *pick = &cb_sets[1];
    for (int i = 0; i < CB_SET_COUNT; i++)
        if (cb_sets[i].w == w && cb_sets[i].h == h) pick = &cb_sets[i];
    s_set = pick;
#if defined(CONFIG_FALCON_LIVE_CAMERA)
    falcon_live_set_size(pick->w, pick->h);
#endif
    ESP_LOGI("ov519.strm", "mode regs -> %ux%u, streaming %ux%u", w, h, pick->w, pick->h);
}

void ov519_stream_reset(void) {
    select_set();
    s_frame = 0;
    s_off   = 0;
    s_phase = PH_IDLE;
    s_idle  = 0;
    s_first = true;
    s_hold_until = esp_timer_get_time() + START_DELAY_US;
    latch_frame();
}

// Rewind to this frame's SOF. A frame whose SOF packet never reached the host is
// dropped in its entirety by every known consumer, so when we lose a packet we
// resend the frame from its header instead of continuing mid-frame. (Skipping a
// lost SOF was exactly why the Xbox saw 467 EOFs but only 1 SOF and therefore
// never assembled a single frame -> blank green preview.)
void ov519_stream_restart_frame(void) {
    s_off   = 0;
    s_idle  = 0;
    s_phase = PH_SOF;
}

bool ov519_stream_at_sof(void) {
    return s_phase == PH_SOF || (s_phase == PH_IDLE && s_idle == 0);
}

uint32_t ov519_stream_next_packet(uint8_t *buf, uint16_t maxpkt) {
    if (maxpkt <= OV519_HDR_LEN) return 0;
    const uint8_t *jpg = s_cur_data;
    uint32_t jlen = s_cur_len;

    // Pad the transmitted image to a multiple of 8 bytes so the EOF length field
    // (image bytes / 8) is EXACT, not rounded up. The Xbox KS framer appears to
    // validate accumulated-bytes == length*8; ceil() made length*8 exceed the real
    // byte count on every non-/8 frame -> "incomplete frame" -> error bit -> backoff.
    // Padding rides AFTER the JPEG EOI (FFD9) as zeros, which every decoder ignores.
    uint32_t plen = (jlen + 7u) & ~7u;                       // frame length rounded up to /8

    if (s_first && s_phase == PH_IDLE) {
        // Stream opens with an empty EOF. Byte 9 bit0 would make the host handler
        // flag an error and invalidate the frame struct, so keep it clear.
        s_first = false;
        write_ov519_header(buf, 0x51);
        buf[9] = 0x00;
        s_hold_until = esp_timer_get_time() + FRAME_GAP_US;
        return OV519_HDR_LEN;
    }

    if (s_phase == PH_SOF) {
        write_ov519_header(buf, 0x50);
        uint32_t room = (uint32_t)maxpkt - OV519_HDR_LEN;   // JPEG bytes in the SOF packet
        uint32_t n = plen < room ? plen : room;
        for (uint32_t i = 0; i < n; i++) buf[OV519_HDR_LEN + i] = (i < jlen) ? jpg[i] : 0x00;
        s_off   = n;
        s_phase = (s_off >= plen) ? PH_EOF : PH_BODY;
        return OV519_HDR_LEN + n;
    }

    if (s_phase == PH_BODY) {
        uint32_t rem = plen - s_off;
        uint32_t n = rem < maxpkt ? rem : maxpkt;           // last body packet is SHORT
        for (uint32_t i = 0; i < n; i++) {
            uint32_t o = s_off + i;
            buf[i] = (o < jlen) ? jpg[o] : 0x00;            // pad past EOI with zeros
        }
        s_off += n;
        if (s_off >= plen) s_phase = PH_EOF;
        return n;
    }

    if (s_phase == PH_IDLE) {
        // Empty inter-frame packet (no marker) — the parser skips it. Pace to ~30fps.
        if (s_idle == 0) { s_phase = PH_SOF; return ov519_stream_next_packet(buf, maxpkt); }
        s_idle--;
        return 0;
    }

    // PH_EOF: header-only publish packet. Per gspca ov519_pkt_scan, the OV519 EOF
    // header carries REAL fields the lenient readers ignore but the Xbox KS parser
    // validates: byte 9 = 0x00 (standard frame WITH image; 0x01 = empty init frame),
    // and bytes 14-15 (LE) = image-data length / 8. We were sending length 0 every
    // frame -> the parser saw a length mismatch and flagged every frame as an error
    // (fail counter -> backoff -> blank green). Fill the real length now.
    uint32_t jlen_done = s_cur_len;                    // accumulated frame == the JPEG
    uint32_t plen_done = (jlen_done + 7u) & ~7u;    // we transmitted this many (padded to /8)
    write_ov519_header(buf, 0x51);
    buf[9] = 0x00;                                  // standard frame, has image
    uint32_t l8 = plen_done / 8;                    // EXACT: l8*8 == bytes actually sent
    buf[14] = (uint8_t)l8;
    buf[15] = (uint8_t)(l8 >> 8);
    s_frame = (s_frame + 1) % s_set->count;
    latch_frame();                                  // newest live frame (or next test card)
    s_off   = 0;
    s_idle  = PACE_IDLE_PACKETS;
    s_phase = PH_IDLE;
    s_hold_until = esp_timer_get_time() + FRAME_GAP_US;
    return OV519_HDR_LEN;
}
