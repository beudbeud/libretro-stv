#include <time.h>
/* libretro.cpp — mednafen Saturn/ST-V libretro core */

#include "libretro.h"
#include "libretro_core_options.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <cmath>
#include <algorithm>
#include <string>
#include <stdarg.h>

/* mednafen headers — found via -I src/ with src/mednafen/ proxy dir */
#include "mednafen.h"          /* types, settings etc. */
#include "mednafen-driver.h"   /* MDFNI_Init, MDFNI_LoadGame, MDFNI_Emulate… */
#include "mednafen.h"          /* MDFN_QSimpleCommand, MDFN_MSC_INSERT_COIN  */
#include "state.h"             /* MDFNSS_SaveSM / LoadSM */
#include "state-driver.h"      /* MDFND_SetStateStatus */
#include "netplay-driver.h"    /* MDFND_NetplayText */
#include "NativeVFS.h"
#include "git.h"
#include "MemoryStream.h"
#include "ExtMemStream.h"
#include "video/surface.h"
#include "video/Deinterlacer.h"

#include "FileStream.h"

#include "ss/ss.h"
#include "ss/vdp1.h"
#include "ss/vdp1_common.h"
#include "ss/vdp2.h"
#include "ss/stvio.h"

using namespace Mednafen;

/* ── Stubs for excluded/unused modules ────────────────────────────────────── */
namespace Mednafen {

/* tests.cpp / testsexp.cpp excluded — provide stubs */
void MDFN_RunCheapTests(void) {}
void MDFN_RunExceptionTests(const unsigned, const unsigned) {}

} /* namespace Mednafen */

/* ── Libretro callbacks ────────────────────────────────────────────────────── */
retro_environment_t       environ_cb      = nullptr;
static retro_log_printf_t         log_cb          = nullptr;
static retro_video_refresh_t      video_cb        = nullptr;
static retro_audio_sample_batch_t audio_batch_cb  = nullptr;
static retro_input_poll_t         input_poll_cb   = nullptr;
static retro_input_state_t        input_state_cb  = nullptr;

/* ── State ─────────────────────────────────────────────────────────────────── */
static MDFNGI  *game_info        = nullptr;
static int      g_last_w         = 0, g_last_h = 0;
static bool     initialized      = false;
static size_t   s_serialize_size = 0;

static constexpr int FB_W = 704, FB_H = 512;

/* Display Rotation core option (libretro SET_ROTATION units):
 * -1 = Auto (follow the game database), else 0/1/2/3 = 0°/90°/180°/270° CCW. */
static int g_rotation_opt = -1;

/* Audio output volume multiplier passed to Mednafen's espec.SoundVolume.
 * 1.0 = unchanged; <1 attenuates, >1 amplifies (Mednafen clamps internally). */
static float g_sound_volume = 1.0f;

/* Effective frontend rotation in libretro SET_ROTATION units (0..3, ×90° CCW).
 * Auto follows the game database (game_info->rotated): horizontal (yoko) games
 * report 0 (no rotation), vertical (TATE) games report 90° so they display
 * upright on a horizontal screen. An explicit value forces that absolute
 * rotation for every game (e.g. "0" = no rotation for a physical TATE screen). */
static unsigned effective_rotation(void)
{
    if(g_rotation_opt >= 0) return (unsigned)g_rotation_opt;      /* forced absolute */
    return game_info ? ((unsigned)game_info->rotated & 3u) : 0u;  /* Auto: game database */
}

/* 90°/270° rotations swap the displayed width/height (and invert aspect). */
static bool rotation_swaps_axes(void)
{
    return (effective_rotation() & 1u) != 0u;
}

/* Report the effective frontend rotation to the frontend. */
static void send_rotation(void)
{
    unsigned rot = effective_rotation();
    environ_cb(RETRO_ENVIRONMENT_SET_ROTATION, &rot);
}

/* Build a retro_game_geometry for an unrotated content size (w x h). When the
 * effective rotation is 90°/270° the displayed image is portrait: swap the
 * reported dimensions and invert the aspect ratio (3:4) so the rotated output
 * keeps correct proportions rather than being stretched into a 4:3 box. */
static retro_game_geometry make_geometry(int w, int h)
{
    retro_game_geometry geo = {};
    if(rotation_swaps_axes()) {
        geo.base_width   = h;  geo.base_height = w;
        geo.max_width    = FB_H; geo.max_height = w;
        geo.aspect_ratio = 3.f / 4.f;
    } else {
        geo.base_width   = w;  geo.base_height = h;
        geo.max_width    = FB_W; geo.max_height = h;
        geo.aspect_ratio = 4.f / 3.f;
    }
    return geo;
}
static MDFN_Surface *surf       = nullptr;
static int32        *line_widths = nullptr;

static constexpr int AUDIO_MAX = 44100;  /* 1s @ 44100Hz, mednafen needs >= 500ms */
static int16_t audio_buf[AUDIO_MAX * 2];


static uint8_t *port_ptr[2] = {};

/* ── Hammer (touchscreen) input — Critter Crusher ──────────────────────────── */
static bool g_is_hammer = false;

/* ── Trackball input — Hashire Patrol Car family (IOGA PORT-G counter mode) ─── */
static bool g_is_trackball = false;

/* ── Mahjong / hanafuda panel ──────────────────────────────────────────────── */
static bool g_is_mahjong = false;
/* Scales libretro RETRO_DEVICE_MOUSE relative deltas into trackball counter
 * units. Tunable; the games read deltas modulo 16-bit so only the ratio matters. */
#define STV_TRACKBALL_SCALE 1
/* Analog-stick → trackball: the stick gives an absolute deflection that we treat
 * as a roll velocity (counter delta per frame). Both stick indices are read since
 * some pads/autoconfigs report the usable stick on the right index.
 * g_trackball_sensitivity is a percentage (100 = default); see retro_run(). */
static int g_trackball_sensitivity = 100;
#define STV_TRACKBALL_ANALOG_DEADZONE 4096   /* ~12.5% of 32767 */
#define STV_TRACKBALL_ANALOG_DIV      80000  /* full deflection ≈ 41 counts/frame @100% */
/* Zero an analog axis value inside the deadzone, pass the rest through. Applied
 * per-stick before summing so an idle, drifting stick can't bias the other. */
static inline int stv_analog_deadzone(int v) {
    return (v > STV_TRACKBALL_ANALOG_DEADZONE || v < -STV_TRACKBALL_ANALOG_DEADZONE) ? v : 0;
}
/* gun buffer layout: [nom_x lo, nom_x hi, nom_y lo, nom_y hi, buttons]
 * nom_x ∈ [0, mouse_scale_x ≈ 21472], nom_y ∈ [mouse_offs_y, mouse_offs_y+mouse_scale_y]
 * RETRO_DEVICE_POINTER [-32768,32767] → this space via (ptr+32768)*scale/65536+offs */

static std::string sys_dir, save_dir;

/* ── BIOS Skip ─────────────────────────────────────────────────────────────── */
static bool        g_stv_skip_bios        = false;
static bool        g_bios_state_saved     = false;
static bool        g_bios_intback_resaved = false;
static bool        g_bios_service_entered = false;
static std::string g_bios_state_path;
static int         g_bios_total_frames    = 0;
/* Strategy: save once at BIOS_SKIP_FALLBACK_FRAMES (900 frames / 15 s),
 * then overwrite once if SMPC INTBACK fires (games that call INTBACK
 * during attract or first input poll get a fresher game-start state).
 * No save is ever written if the operator entered test/service mode. */
static const int   BIOS_SKIP_FALLBACK_FRAMES = 1080; /* 18 s at 60 fps */

/* ── Deinterlacer ──────────────────────────────────────────────────────────── */
/* Sentinel for the render-thread modes (VDP2::SetRenderDeinterlace) — bypasses
 * the SW Deinterlacer. Any other value is a real Deinterlacer enum constant
 * (DEINT_BOB, DEINT_WEAVE, etc.). */
static constexpr unsigned DEINT_OFF_SENTINEL = ~0u;
static Deinterlacer* g_deint      = nullptr;
static unsigned      g_deint_type = DEINT_OFF_SENTINEL;
static bool          g_prev_interlaced = false;

/* ── Logger ────────────────────────────────────────────────────────────────── */
static void lr_log(retro_log_level lvl, const char *fmt, ...)
{
    if(!log_cb) return;
    char buf[1024]; va_list ap;
    va_start(ap,fmt); vsnprintf(buf,sizeof(buf),fmt,ap); va_end(ap);
    log_cb(lvl, "%s", buf);
}

/* ── Required mednafen driver callbacks ────────────────────────────────────── */
namespace Mednafen {

void MDFND_OutputNotice(MDFN_NoticeType t, const char *s) noexcept
{
    lr_log(t==MDFN_NOTICE_ERROR ? RETRO_LOG_ERROR : RETRO_LOG_INFO,
           "[mdfn] %s\n", s);
}

void MDFND_OutputInfo(const char *s) noexcept
{
    lr_log(RETRO_LOG_INFO, "[mdfn] %s", s);
}

void MDFND_MidSync(EmulateSpecStruct *espec, const unsigned flags)
{
    if((flags & MIDSYNC_FLAG_UPDATE_INPUT) && input_poll_cb)
        input_poll_cb();
}

bool MDFND_CheckNeedExit(void) { return false; }
void MDFND_MediaSetNotification(uint32, uint32, uint32, uint32) {}
void MDFND_SetStateStatus(StateStatusStruct *) noexcept {}
void MDFND_SetMovieStatus(StateStatusStruct *) noexcept {}
void MDFND_NetplayText(const char *, bool) {}
void MDFND_NetplaySetHints(bool, bool, uint32) {}
void MDFND_DispMessage(char *) {}

} /* namespace Mednafen */

/* ── Input mapping ─────────────────────────────────────────────────────────────
 *
 * Saturn gamepad DPtr format: uint16 LE bitfield (2 bytes).
 * IODevice_Gamepad::UpdateInput: buttons = (~(data[0]|(data[1]<<8))) &~0x3000
 * Bit=1 in data → button pressed (inverted inside mednafen).
 *
 * Bit layout (from beetle-saturn/input.cpp input_map_pad + gamepad.cpp):
 *  Position → libretro button → Saturn button
 *   0  : L1 (RETRO L)      → Z
 *   1  : X  (RETRO X)      → Y
 *   2  : Y  (RETRO Y)      → X
 *   3  : R2 (RETRO R2)     → R (Right Shoulder)
 *   4  : Up                → Up
 *   5  : Down              → Down
 *   6  : Left              → Left
 *   7  : Right             → Right
 *   8  : A  (RETRO A)      → B
 *   9  : R1 (RETRO R)      → C
 *  10  : B  (RETRO B)      → A
 *  11  : Start             → Start
 *  15  : L2 (RETRO L2)     → L (Left Shoulder)
 *
 * ST-V Builtin port 12 (IDII_Builtin in smpc.cpp):
 *  bit 0 = SS reset   (cleared by STVIO_TransformInput)
 *  bit 1 = smpc_reset
 *  bit 2 = stv_test     → mapped to Select player 1
 *  bit 3 = stv_service  → mapped to L3 player 1
 *  bit 4 = stv_pause    → mapped to R3 player 1
 *
 * Coin insertion: mapped to Select (RETRO_DEVICE_ID_JOYPAD_SELECT)
 *   via STVIO coin mechanism on port data
 * ──────────────────────────────────────────────────────────────────────────── */

/* Input map following beetle-saturn's exact bit positions */
enum {
    SAT_BIT_Z     = 0,   /* L1  */
    SAT_BIT_Y     = 1,   /* X   */
    SAT_BIT_X     = 2,   /* Y   */
    SAT_BIT_R     = 3,   /* R2  */
    SAT_BIT_UP    = 4,
    SAT_BIT_DOWN  = 5,
    SAT_BIT_LEFT  = 6,
    SAT_BIT_RIGHT = 7,
    SAT_BIT_B     = 8,   /* A   */
    SAT_BIT_C     = 9,   /* R1  */
    SAT_BIT_A     = 10,  /* B   */
    SAT_BIT_START = 11,
    SAT_BIT_L     = 15,  /* L2  */
};

static const struct { unsigned retro; unsigned bit; } s_pad_map[] = {
    { RETRO_DEVICE_ID_JOYPAD_L,     SAT_BIT_Z     },  /* L1  → Z  */
    { RETRO_DEVICE_ID_JOYPAD_X,     SAT_BIT_Y     },  /* X   → Y  */
    { RETRO_DEVICE_ID_JOYPAD_Y,     SAT_BIT_X     },  /* Y   → X  */
    { RETRO_DEVICE_ID_JOYPAD_R2,    SAT_BIT_R     },  /* R2  → R  */
    { RETRO_DEVICE_ID_JOYPAD_UP,    SAT_BIT_UP    },
    { RETRO_DEVICE_ID_JOYPAD_DOWN,  SAT_BIT_DOWN  },
    { RETRO_DEVICE_ID_JOYPAD_LEFT,  SAT_BIT_LEFT  },
    { RETRO_DEVICE_ID_JOYPAD_RIGHT, SAT_BIT_RIGHT },
    { RETRO_DEVICE_ID_JOYPAD_A,     SAT_BIT_B     },  /* A   → B  */
    { RETRO_DEVICE_ID_JOYPAD_R,     SAT_BIT_C     },  /* R1  → C  */
    { RETRO_DEVICE_ID_JOYPAD_B,     SAT_BIT_A     },  /* B   → A  */
    { RETRO_DEVICE_ID_JOYPAD_START, SAT_BIT_START },
    { RETRO_DEVICE_ID_JOYPAD_L2,    SAT_BIT_L     },  /* L2  → L  */
};

/* ── Mahjong / hanafuda panel ──
 * 21 keys plus Start don't fit on a pad, so its 8 main buttons have three
 * layers: alone = tiles A-H, with R1 held = tiles I-N, with L1 held = calls. */
#define MJ_NONE MDFN_IEN_SS::STV_MJ__COUNT
static const struct { unsigned retro; uint8_t key[3]; } s_mahjong_pad[8] = {
    /*                                alone                    + R1                     + L1 */
    { RETRO_DEVICE_ID_JOYPAD_LEFT,  { MDFN_IEN_SS::STV_MJ_A, MDFN_IEN_SS::STV_MJ_I, MDFN_IEN_SS::STV_MJ_CHI      } },
    { RETRO_DEVICE_ID_JOYPAD_DOWN,  { MDFN_IEN_SS::STV_MJ_B, MDFN_IEN_SS::STV_MJ_J, MDFN_IEN_SS::STV_MJ_PON      } },
    { RETRO_DEVICE_ID_JOYPAD_UP,    { MDFN_IEN_SS::STV_MJ_C, MDFN_IEN_SS::STV_MJ_K, MDFN_IEN_SS::STV_MJ_KAN      } },
    { RETRO_DEVICE_ID_JOYPAD_RIGHT, { MDFN_IEN_SS::STV_MJ_D, MDFN_IEN_SS::STV_MJ_L, MDFN_IEN_SS::STV_MJ_REACH    } },
    { RETRO_DEVICE_ID_JOYPAD_Y,     { MDFN_IEN_SS::STV_MJ_E, MDFN_IEN_SS::STV_MJ_M, MDFN_IEN_SS::STV_MJ_FLIPFLOP } },
    { RETRO_DEVICE_ID_JOYPAD_B,     { MDFN_IEN_SS::STV_MJ_F, MDFN_IEN_SS::STV_MJ_N, MDFN_IEN_SS::STV_MJ_RON      } },
    { RETRO_DEVICE_ID_JOYPAD_X,     { MDFN_IEN_SS::STV_MJ_G, MJ_NONE,               MDFN_IEN_SS::STV_MJ_BET      } },
    { RETRO_DEVICE_ID_JOYPAD_A,     { MDFN_IEN_SS::STV_MJ_H, MJ_NONE,               MJ_NONE                      } },
};
/* Keyboard keys besides the letters A-N, same defaults as MAME. */
static const struct { unsigned retro; uint8_t key; } s_mahjong_kbd[] = {
    { RETROK_LCTRL,  MDFN_IEN_SS::STV_MJ_KAN      },
    { RETROK_LALT,   MDFN_IEN_SS::STV_MJ_PON      },
    { RETROK_SPACE,  MDFN_IEN_SS::STV_MJ_CHI      },
    { RETROK_LSHIFT, MDFN_IEN_SS::STV_MJ_REACH    },
    { RETROK_z,      MDFN_IEN_SS::STV_MJ_RON      },
    { RETROK_3,      MDFN_IEN_SS::STV_MJ_BET      },
    { RETROK_y,      MDFN_IEN_SS::STV_MJ_FLIPFLOP },
    { RETROK_1,      MDFN_IEN_SS::STV_MJ_START    },
};
/* Key each pad button is holding down, fixed when it is pressed so that letting
 * go of L1/R1 first can't turn a call into a discard. */
static uint8_t g_mahjong_held[2][8];

static void update_mahjong_panel()
{
    for(int p = 0; p < 2; p++) {
        uint32_t keys = 0;

        if(p == 0) {
            for(unsigned i = 0; i < 14; i++)
                if(input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_a + i))
                    keys |= 1u << (MDFN_IEN_SS::STV_MJ_A + i);
            for(auto &k : s_mahjong_kbd)
                if(input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, k.retro))
                    keys |= 1u << k.key;
        }
        /* RetroArch also binds some of these keys to the pad (A key = Y button):
         * the panel key wins. */
        const bool from_keyboard = keys != 0;

        const bool l1 = input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L);
        const bool r1 = input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R);
        const unsigned layer = l1 ? 2 : r1 ? 1 : 0;
        for(unsigned i = 0; i < 8; i++) {
            uint8_t &held = g_mahjong_held[p][i];
            if(!input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, s_mahjong_pad[i].retro))
                held = 0;
            else if(!held)
                held = 1 + (from_keyboard ? (unsigned)MJ_NONE : s_mahjong_pad[i].key[layer]);
            if(held && held - 1 < MJ_NONE)
                keys |= 1u << (held - 1);
        }
        if(input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START))
            keys |= 1u << MDFN_IEN_SS::STV_MJ_START;

        MDFN_IEN_SS::STVIO_SetMahjong(p, keys);
    }
}

static uint8_t *builtin_ptr = nullptr;

/* Track coin button edge to pulse coin signal */
static bool coin_was_pressed[2] = {};

/* ── Operator buttons on a long hold ──
 * Arcade panels have no stick to click, so TEST / SERVICE can be moved onto
 * Start held 5 s / Start + B held 5 s. The press fires once, the moment the
 * hold time is reached; the chord must be released before it fires again.
 * Counted in frames of the game refresh rate, so the press is deterministic. */
static bool g_test_on_hold    = false;  /* mednafen_stv_test_button    = start_hold   */
static bool g_service_on_hold = false;  /* mednafen_stv_service_button = start_b_hold */
struct long_hold {
    unsigned held = 0, press = 0; bool fired = false;
    bool update(bool down, unsigned threshold, unsigned press_len) {
        if(!down) { held = 0; fired = false; }
        else if(!fired && ++held >= threshold) { fired = true; press = press_len; }
        if(!press) return false;
        press--; return true;
    }
    void reset() { held = 0; press = 0; fired = false; }
};
static long_hold g_test_hold, g_service_hold;
#define OPERATOR_HOLD_SECONDS  5.0
#define OPERATOR_PRESS_SECONDS 0.2

static void update_input()
{
    if(!input_poll_cb || !input_state_cb) return;
    input_poll_cb();

    /* ── Player inputs ── */
    if(g_is_hammer) {
        /* Critter Crusher: touchscreen via RETRO_DEVICE_POINTER.
         * Convert pointer [-32768,32767] to mednafen gun buffer space:
         *   nom_x = (ptr_x + 32768) * mouse_scale_x / 65536 + mouse_offs_x
         *   nom_y = (ptr_y + 32768) * mouse_scale_y / 65536 + mouse_offs_y
         * STVIO then maps nom_x → x∈[0,62], nom_y → y∈[0,46] for the grid. */
        if(port_ptr[0]) {
            /* game_info is always non-null here (retro_run() guards before calling update_input) */
            const int16_t ptr_x = (int16_t)input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
            const int16_t ptr_y = (int16_t)input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
            const bool pressed  = (bool)input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED);

            const int16_t nom_x = (int16_t)((float)((int32_t)ptr_x + 32768) * game_info->mouse_scale_x / 65536.0f + game_info->mouse_offs_x);
            const int16_t nom_y = (int16_t)((float)((int32_t)ptr_y + 32768) * game_info->mouse_scale_y / 65536.0f + game_info->mouse_offs_y);

            MDFN_en16lsb(port_ptr[0] + 0, (uint16_t)nom_x);
            MDFN_en16lsb(port_ptr[0] + 2, (uint16_t)nom_y);
            port_ptr[0][4] = pressed ? 0x01 : 0x00;
        }
    } else {
        for(int p = 0; p < 2; p++) {
            if(!port_ptr[p]) continue;

            uint16_t bits = 0;
            for(auto &m : s_pad_map)
                if(input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, m.retro))
                    bits |= (1u << m.bit);

            /* No simultaneous opposite directions */
            if((bits & (1<<SAT_BIT_UP))   && (bits & (1<<SAT_BIT_DOWN)))
                bits &= ~((1<<SAT_BIT_UP)|(1<<SAT_BIT_DOWN));
            if((bits & (1<<SAT_BIT_LEFT)) && (bits & (1<<SAT_BIT_RIGHT)))
                bits &= ~((1<<SAT_BIT_LEFT)|(1<<SAT_BIT_RIGHT));

            port_ptr[p][0] = (uint8_t)(bits & 0xFF);
            port_ptr[p][1] = (uint8_t)(bits >> 8);
        }
    }

    /* ── Trackball (Hashire Patrol Car family) ──
     * Feed relative mouse motion into STVIO's PORT-G counters. Buttons already
     * went through the gamepad path above (port 0). */
    if(g_is_trackball) {
        int dx = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X) * STV_TRACKBALL_SCALE;
        int dy = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y) * STV_TRACKBALL_SCALE;

        /* Analog stick as a velocity source: deflection past the deadzone adds a
         * per-frame delta scaled by the sensitivity option, letting these arcade
         * trackball games be played with a normal gamepad. Read both stick
         * indices (some pads/autoconfigs report the usable stick on the right
         * index) and deadzone each before summing — only one is ever deflected. */
        int lx = input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,  RETRO_DEVICE_ID_ANALOG_X);
        int ly = input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,  RETRO_DEVICE_ID_ANALOG_Y);
        int rx = input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X);
        int ry = input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y);
        int ax = stv_analog_deadzone(lx) + stv_analog_deadzone(rx);
        int ay = stv_analog_deadzone(ly) + stv_analog_deadzone(ry);

        /* D-pad as a fixed-velocity movement source. Works on its own and also
         * catches the case where RetroArch's Analog-to-Digital converts the
         * stick into D-pad presses (then the analog read above stays 0). The
         * step equals a full stick deflection, scaled by the same sensitivity. */
        if(input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT))  ax -= 32767;
        if(input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT)) ax += 32767;
        if(input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP))    ay -= 32767;
        if(input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN))  ay += 32767;

        /* Carry the fraction of a count from frame to frame: truncating each
         * frame made a light deflection at low sensitivity move nothing. */
        static int64_t rem_x, rem_y;
        rem_x += (int64_t)ax * g_trackball_sensitivity;
        rem_y += (int64_t)ay * g_trackball_sensitivity;
        dx += (int)(rem_x / STV_TRACKBALL_ANALOG_DIV);
        dy += (int)(rem_y / STV_TRACKBALL_ANALOG_DIV);
        rem_x %= STV_TRACKBALL_ANALOG_DIV;
        rem_y %= STV_TRACKBALL_ANALOG_DIV;

        MDFN_IEN_SS::STVIO_SetTrackball(dx, dy);
    }

    if(g_is_mahjong)
        update_mahjong_panel();

    /* ── ST-V Builtin port 12 (Test / Service / Pause / Coin) ──
     *
     * Mapping:
     *   Select (P1) → Coin insert P1  (via STVIO CoinPending mechanism)
     *   Select (P2) → Coin insert P2
     *   L3    (P1)  → Test button      (operator menu)
     *   R3    (P1)  → Service button   (free credit)
     *   R3    (P2)  → Pause button
     */
    if(builtin_ptr) {
        uint8_t b = 0;

        double fps = (double)game_info->fps / (65536.0 * 256.0);
        unsigned hold_frames  = std::max(1u, (unsigned)lround(OPERATOR_HOLD_SECONDS  * fps));
        unsigned press_frames = std::max(1u, (unsigned)lround(OPERATOR_PRESS_SECONDS * fps));
        bool start = input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START);
        bool btn_b = input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B);

        /* Test button (bit 2): L3, or Start alone held 5 s. B pressed during a
         * Start hold turns it into the Service chord, so one gesture never
         * fires both buttons. Start and B still reach the game meanwhile. */
        bool test = g_test_on_hold
            ? g_test_hold.update(start && !btn_b, hold_frames, press_frames)
            : input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3) != 0;
        if(test) b |= (1 << 2);

        /* Service button (bit 3): R3, or Start + B held 5 s */
        bool service = g_service_on_hold
            ? g_service_hold.update(start && btn_b, hold_frames, press_frames)
            : input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3) != 0;
        if(service) b |= (1 << 3);

        /* Pause button (bit 4) */
        if(input_state_cb(1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3))
            b |= (1 << 4);

        builtin_ptr[0] = b;
    }

    /* ── Coin insertion via Select button ──
     * MDFN_QSimpleCommand(MDFN_MSC_INSERT_COIN) is the clean API:
     * it calls STVIO_InsertCoin() → increments CoinPending counter.
     * Edge detect: only trigger once per button press, not on hold. */
    for(int p = 0; p < 2; p++) {
        bool coin_now = input_state_cb(p, RETRO_DEVICE_JOYPAD, 0,
                                       RETRO_DEVICE_ID_JOYPAD_SELECT);
        if(coin_now && !coin_was_pressed[p])
            MDFN_QSimpleCommand(MDFN_MSC_INSERT_COIN);
        coin_was_pressed[p] = coin_now;
    }
}

/* Input descriptors — shown in RetroArch's control remapping UI. An operator
 * button moved onto a long hold leaves the list: its stick click is ignored. */
static void send_input_descriptors()
{
    static const struct retro_input_descriptor desc_hammer[] = {
        {0,RETRO_DEVICE_POINTER,0,RETRO_DEVICE_ID_POINTER_X,      "Touch X"},
        {0,RETRO_DEVICE_POINTER,0,RETRO_DEVICE_ID_POINTER_Y,      "Touch Y"},
        {0,RETRO_DEVICE_POINTER,0,RETRO_DEVICE_ID_POINTER_PRESSED,"Touch"},
        {0,RETRO_DEVICE_JOYPAD, 0,RETRO_DEVICE_ID_JOYPAD_SELECT,  "Insert Coin"},
        {0,RETRO_DEVICE_JOYPAD, 0,RETRO_DEVICE_ID_JOYPAD_L3,      "Test Button"},
        {0,RETRO_DEVICE_JOYPAD, 0,RETRO_DEVICE_ID_JOYPAD_R3,      "Service Button"},
        {0,0,0,0,nullptr},
    };
#define MEDAL_DESC \
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_A,     "Power Button"}, \
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_X,     "Button 5 / Magnet Sensor"}, \
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_START, "Select Button"}, \
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_Y,     "Insert Medal"}, \
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_SELECT,"Insert Coin"}, \
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_L3,    "Test Button"}, \
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_R3,    "Service Button"}
    static const struct retro_input_descriptor desc_medal[] = {
        MEDAL_DESC,
        {0,0,0,0,nullptr},
    };
    static const struct retro_input_descriptor desc_trackball[] = {
        {0,RETRO_DEVICE_ANALOG,RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X,"Trackball X"},
        {0,RETRO_DEVICE_ANALOG,RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y,"Trackball Y"},
        {0,RETRO_DEVICE_ANALOG,RETRO_DEVICE_INDEX_ANALOG_RIGHT,RETRO_DEVICE_ID_ANALOG_X,"Trackball X"},
        {0,RETRO_DEVICE_ANALOG,RETRO_DEVICE_INDEX_ANALOG_RIGHT,RETRO_DEVICE_ID_ANALOG_Y,"Trackball Y"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_LEFT, "Trackball Left"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_RIGHT,"Trackball Right"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_UP,   "Trackball Up"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_DOWN, "Trackball Down"},
        MEDAL_DESC,
        {0,0,0,0,nullptr},
    };
#undef MEDAL_DESC
#define MAHJONG_DESC(p) \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_LEFT,  "Tile A / R1: I / L1: Chi"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_DOWN,  "Tile B / R1: J / L1: Pon"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_UP,    "Tile C / R1: K / L1: Kan"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_RIGHT, "Tile D / R1: L / L1: Reach"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_Y,     "Tile E / R1: M / L1: Flip-Flop"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_B,     "Tile F / R1: N / L1: Ron"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_X,     "Tile G / L1: Bet"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_A,     "Tile H"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_R,     "Tiles I-N (hold)"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_L,     "Calls (hold)"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_START, "Start"}, \
        {p,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_SELECT,"Insert Coin"}
    static const struct retro_input_descriptor desc_mahjong[] = {
        MAHJONG_DESC(0),
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_L3,    "Test Button"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_R3,    "Service Button"},
        MAHJONG_DESC(1),
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_R3,    "Pause Button"},
        {0,0,0,0,nullptr},
    };
#undef MAHJONG_DESC
    static const struct retro_input_descriptor desc[] = {
        /* Player 1 */
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_UP,    "Up"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_DOWN,  "Down"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_LEFT,  "Left"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_START, "Start"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_B,     "A"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_A,     "B"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_R,     "C"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_Y,     "X"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_X,     "Y"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_L,     "Z"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_L2,    "Left Shoulder (L)"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_R2,    "Right Shoulder (R)"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_SELECT,"Insert Coin"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_L3,    "Test Button"},
        {0,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_R3,    "Service Button"},
        /* Player 2 */
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_UP,    "Up"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_DOWN,  "Down"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_LEFT,  "Left"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_START, "Start"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_B,     "A"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_A,     "B"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_R,     "C"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_Y,     "X"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_X,     "Y"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_L,     "Z"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_L2,    "Left Shoulder (L)"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_R2,    "Right Shoulder (R)"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_SELECT,"Insert Coin"},
        {1,RETRO_DEVICE_JOYPAD,0,RETRO_DEVICE_ID_JOYPAD_R3,    "Pause Button"},
        {0,0,0,0,nullptr},
    };
    const struct retro_input_descriptor *src =
        g_is_hammer ? desc_hammer : g_is_trackball ? desc_trackball
        : g_is_mahjong ? desc_mahjong
        : MDFN_IEN_SS::STVIO_IsMedalCabinet() ? desc_medal : desc;
    static struct retro_input_descriptor out[sizeof(desc) / sizeof(desc[0])];
    unsigned n = 0;
    for(; src->description; src++) {
        bool p1_pad = src->port == 0 && src->device == RETRO_DEVICE_JOYPAD;
        if(p1_pad && src->id == RETRO_DEVICE_ID_JOYPAD_L3 && g_test_on_hold)    continue;
        if(p1_pad && src->id == RETRO_DEVICE_ID_JOYPAD_R3 && g_service_on_hold) continue;
        out[n++] = *src;
    }
    out[n] = {0,0,0,0,nullptr};
    environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void*)out);
}

/* ── Core options ─────────────────────────────────────────────────────────── */

/* Option definitions live in libretro_core_options.h as a single v2 source of
 * truth; libretro_set_core_options() (called from retro_set_environment) handles
 * down-conversion to the v1 and legacy formats. */

static void apply_options()
{
    if(!initialized) return;
    struct retro_variable var = {};

#define BOOL_OPT(opt_key, setting) \
    var.key = (opt_key); \
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE,&var) && var.value) \
        MDFNI_SetSetting(setting, strcmp(var.value,"enabled")==0?"1":"0");

#define STR_OPT(opt_key, setting) \
    var.key = (opt_key); \
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE,&var) && var.value) \
        MDFNI_SetSetting(setting, var.value);

    /* Region: "auto" enables autodetect; explicit region disables it. */
    var.key = "mednafen_stv_region";
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
        if(strcmp(var.value, "auto") == 0) {
            MDFNI_SetSetting("ss.region_autodetect", "1");
        } else {
            MDFNI_SetSetting("ss.region_autodetect", "0");
            MDFNI_SetSetting("ss.region_default", var.value);
        }
    }
    BOOL_OPT("mednafen_stv_h_overscan",   "ss.h_overscan");
    BOOL_OPT("mednafen_stv_h_blend",      "ss.h_blend");
    BOOL_OPT("mednafen_stv_correct_aspect","ss.correct_aspect");
    STR_OPT ("mednafen_stv_slstart",      "ss.slstart");
    STR_OPT ("mednafen_stv_slend",        "ss.slend");
    STR_OPT ("mednafen_stv_cart",         "ss.cart");
    BOOL_OPT("mednafen_stv_autortc",      "ss.smpc.autortc");
    STR_OPT ("mednafen_stv_cpu_cache",    "ss.cpu_cache_stv");
    BOOL_OPT("mednafen_stv_sound_thread", "ss.sound.threaded");
    BOOL_OPT("mednafen_stv_vdp1_thread",  "ss.vdp1.threaded");
    BOOL_OPT("mednafen_stv_sh2_relaxed_sync", "ss.sh2.relaxed_sync");
#undef BOOL_OPT
#undef STR_OPT

    /* Improved mesh transparency: forwarded to VDP1::SetMeshImproved,
     * which sets a module-level bool read by VDP1 rasterisation and
     * VDP2 compositing. Called on the emulator main thread, same
     * thread that runs the renderer, so no synchronisation needed. */
    var.key = "mednafen_stv_skip_bios";
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        g_stv_skip_bios = (strcmp(var.value, "enabled") == 0);

    var.key = "mednafen_stv_mesh_transparency";
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        MDFN_IEN_SS::VDP1::SetMeshImproved(strcmp(var.value, "enabled") == 0);

    /* Touchscreen crosshair. STVIO_SetCrosshairsColor is a no-op for non-HAMMER games.
     * color > 0xFFFFFF disables drawing (chair_draw = color <= 0xFFFFFF in gun.cpp). */
    {
        bool crosshair_on = true;
        var.key = "mednafen_stv_crosshair";
        if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            crosshair_on = strcmp(var.value, "disabled") != 0;

        uint32_t color = 0xFFFFFFFFu; /* hidden */
        if(crosshair_on) {
            static const struct { const char *name; uint32_t rgb; } s_colors[] = {
                { "white",  0xFFFFFFu }, { "red",    0xFF0000u },
                { "green",  0x00FF00u }, { "blue",   0x0000FFu },
                { "yellow", 0xFFFF00u }, { "cyan",   0x00FFFFu },
            };
            color = 0xFFFFFFu; /* white default */
            var.key = "mednafen_stv_crosshair_color";
            if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
                for(const auto &e : s_colors) {
                    if(!strcmp(var.value, e.name)) { color = e.rgb; break; }
                }
            }
        }
        MDFN_IEN_SS::STVIO_SetCrosshairsColor(0, color);
    }

    /* Deinterlacer: "off" (renderer-side bob) and "blend" run on the VDP2
     * render thread as lines are produced (no main-thread cost); the other
     * values pick a SW Deinterlacer post-processor invoked after
     * MDFNI_Emulate ("blend_sw" is Mednafen's original blend).
     *
     * Default ("off" / unknown value) is the renderer-side bob. */
    var.key = "mednafen_stv_deinterlacer";
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
        unsigned new_type = DEINT_OFF_SENTINEL;
        unsigned render_mode = MDFN_IEN_SS::VDP2::RDEINT_BOB;

        if     (!strcmp(var.value, "weave"))      { new_type = Deinterlacer::DEINT_WEAVE;      render_mode = MDFN_IEN_SS::VDP2::RDEINT_NONE; }
        else if(!strcmp(var.value, "bob"))        { new_type = Deinterlacer::DEINT_BOB;        render_mode = MDFN_IEN_SS::VDP2::RDEINT_NONE; }
        else if(!strcmp(var.value, "bob_offset")) { new_type = Deinterlacer::DEINT_BOB_OFFSET; render_mode = MDFN_IEN_SS::VDP2::RDEINT_NONE; }
        else if(!strcmp(var.value, "blend"))      { render_mode = MDFN_IEN_SS::VDP2::RDEINT_BLEND; }
        else if(!strcmp(var.value, "blend_sw"))   { new_type = Deinterlacer::DEINT_BLEND;      render_mode = MDFN_IEN_SS::VDP2::RDEINT_NONE; }
        else if(!strcmp(var.value, "blend_rg"))   { new_type = Deinterlacer::DEINT_BLEND_RG;   render_mode = MDFN_IEN_SS::VDP2::RDEINT_NONE; }

        const bool use_renderer_bob = (render_mode != MDFN_IEN_SS::VDP2::RDEINT_NONE);	/* SW deinterlacer bypassed */
        MDFN_IEN_SS::VDP2::SetRenderDeinterlace(render_mode);

        if(new_type != g_deint_type) {
            delete g_deint;
            g_deint = use_renderer_bob ? nullptr : Deinterlacer::Create(new_type);
            g_deint_type = new_type;
            g_prev_interlaced = false; /* force ClearState on next interlaced frame */
        }
    }

    /* Display Rotation: -1 = Auto (game database), else 0/1/2/3 SET_ROTATION
     * units. effective_rotation() interprets these; the matching SET_ROTATION /
     * SET_GEOMETRY updates are driven from retro_run() (and retro_load_game /
     * retro_get_system_av_info). */
    var.key = "mednafen_stv_rotation";
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
        if      (!strcmp(var.value, "auto")) g_rotation_opt = -1;
        else if (!strcmp(var.value, "90"))   g_rotation_opt = 1;
        else if (!strcmp(var.value, "180"))  g_rotation_opt = 2;
        else if (!strcmp(var.value, "270"))  g_rotation_opt = 3;
        else                                 g_rotation_opt = 0; /* "0" */
    }

    /* Audio Volume: percentage → multiplier for espec.SoundVolume (applied by
     * Mednafen during MDFNI_Emulate). Changeable at runtime; no restart needed. */
    var.key = "mednafen_stv_volume";
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
        int pct = atoi(var.value);
        if(pct < 0) pct = 0;
        g_sound_volume = (float)pct / 100.0f;
    }

    var.key = "mednafen_stv_trackball_sensitivity";
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
        int pct = atoi(var.value);
        if(pct < 1) pct = 1;
        g_trackball_sensitivity = pct;
    }

    bool test_before = g_test_on_hold, service_before = g_service_on_hold;
    var.key = "mednafen_stv_test_button";
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        g_test_on_hold = !strcmp(var.value, "start_hold");
    var.key = "mednafen_stv_service_button";
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        g_service_on_hold = !strcmp(var.value, "start_b_hold");
    if(test_before != g_test_on_hold || service_before != g_service_on_hold) {
        /* A hold started under the other setting must not fire under this one. */
        g_test_hold.reset();
        g_service_hold.reset();
        /* The frontend shows where each control is; the load publishes them itself. */
        if(game_info) send_input_descriptors();
    }
}

/* ── API ───────────────────────────────────────────────────────────────────── */

RETRO_API unsigned retro_api_version(void) { return RETRO_API_VERSION; }

RETRO_API void retro_set_environment(retro_environment_t cb)
{
    environ_cb = cb;
    struct retro_log_callback lc = {};
    if(cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &lc)) log_cb = lc.log;

    bool categories_supported = false;
    libretro_set_core_options(cb, &categories_supported);
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb)          { video_cb = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t)               {}
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb){ audio_batch_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb)                { input_poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb)              { input_state_cb = cb; }

RETRO_API void retro_get_system_info(struct retro_system_info *info)
{
    memset(info, 0, sizeof(*info));
    info->library_name     = "Mednafen STV";
    info->library_version  = LIBRETRO_CORE_VERSION;
    info->valid_extensions = "zip|ic8|bin|cue|toc|ccd|chd|m3u";
    info->need_fullpath    = true;
    info->block_extract    = true;   /* mednafen handles zip extraction itself */
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info *info)
{
    memset(info, 0, sizeof(*info));
    /* Fixed initial geometry — never conditional on game_info.
     * Like Beetle PCE Fast: retro_get_system_av_info reports constants,
     * actual resolution updates go via SET_GEOMETRY in retro_run.
     * 320x240 @ 59.826Hz is the Saturn NTSC nominal.                   */
    /* Use actual nominal dimensions from loaded game when available.
     * nominal_height = slend - slstart + 1, computed by VDP2REND_SetGetVideoParams.
     * MAME reports 224 (8..231) for RSgun — we match that with our defaults.
     *
     * CRITICAL for SwitchRes: max_height must equal base_height, NOT FB_H.
     * RetroArch passes max_height to SwitchRes as the "source" height.
     * If max_height=512 (FB_H), SwitchRes computes Y_fractal = 240/512 = 0.47
     * instead of 240/448 = 0.535 that MAME gets with its 224-line geometry. */
    int nom_w = game_info ? game_info->nominal_width  : 320;
    int nom_h = game_info ? game_info->nominal_height : 224;
    /* make_geometry applies the effective rotation: 90°/270° swap the reported
     * dimensions and invert the aspect ratio. max_height = base_height (not
     * FB_H) keeps SwitchRes's fractal Y calc correct. */
    info->geometry = make_geometry(nom_w, nom_h);
    info->timing.fps            = game_info
        ? (double)game_info->fps / (65536.0 * 256.0) : 59.826;
    info->timing.sample_rate    = 44100.0;
}



RETRO_API void retro_init(void)
{
    if(initialized) return;
    const char *dir = nullptr;
    if(environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) && dir) sys_dir  = dir;
    if(environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY,   &dir) && dir) save_dir = dir;
    if(sys_dir.empty())  sys_dir  = ".";
    if(save_dir.empty()) save_dir = ".";

    if(!MDFNI_Init()) { lr_log(RETRO_LOG_ERROR,"MDFNI_Init failed\n"); return; }

    // Use basedir = save_dir for mednafen internal files (state, sav, etc.)
    if(!MDFNI_InitFinalize(save_dir.c_str()))
    { lr_log(RETRO_LOG_ERROR,"MDFNI_InitFinalize failed\n"); MDFNI_Kill(); return; }

    // Point firmware path directly to RetroArch system directory.
    // BIOS files must be placed flat in system_dir (e.g. /recalbox/share/bios/).
    // Setting an absolute path makes mednafen use it directly without any
    // subdirectory search (no firmware/ subfolder needed).
    MDFNI_SetSetting("filesys.path_firmware", sys_dir.c_str());

    // BIOS filenames — mednafen builds: sys_dir + "/" + filename
    MDFNI_SetSetting("ss.bios_stv_jp",   "epr-20091.ic8");   // ST-V Japan
    MDFNI_SetSetting("ss.bios_stv_asia", "epr-19854.ic8");   // ST-V Asia/Taiwan
    MDFNI_SetSetting("ss.bios_stv_na",   "epr-17952a.ic8");  // ST-V North America
    MDFNI_SetSetting("ss.bios_stv_eu",   "epr-17954a.ic8");  // ST-V Europe
    MDFNI_SetSetting("ss.bios_jp",      "sega_101.bin");    // Saturn Japan (unused for ST-V)
    MDFNI_SetSetting("ss.bios_na_eu",   "mpr-17933.bin");   // Saturn NA/EU (unused for ST-V)

    /* XRGB8888: opp=4, R at bit16, G at bit8, B at bit0, A at bit24 */
    MDFN_PixelFormat pf(MDFN_COLORSPACE_RGB, 4, 16, 8, 0, 24);
    surf        = new MDFN_Surface(nullptr, FB_W, FB_H, FB_W, pf);
    line_widths = new int32[FB_H];

    initialized = true;
    lr_log(RETRO_LOG_INFO,"Mednafen STV initialized\n");
}

RETRO_API void retro_deinit(void)
{
    if(!initialized) return;
    if(game_info) { MDFNI_CloseGame(); game_info = nullptr; }
    MDFNI_Kill();
    delete surf;          surf = nullptr;
    delete[] line_widths; line_widths = nullptr;
    delete g_deint;       g_deint = nullptr;
    g_deint_type = DEINT_OFF_SENTINEL;
    g_prev_interlaced = false;
    initialized = false;
}

RETRO_API bool retro_load_game(const struct retro_game_info *game)
{
    if(!initialized || !game || !game->path) return false;
    apply_options();

    /* MDFN_SS_SETTINGS="ss.affinity.vdp2=2;ss.sound.threaded=0": raw Mednafen
     * settings for experiments with tests/stv_headless (no core option needed). */
    if(const char *env = getenv("MDFN_SS_SETTINGS")) {
        std::string kv(env);
        size_t pos = 0;
        while(pos < kv.size()) {
            size_t end = kv.find(';', pos); if(end == std::string::npos) end = kv.size();
            size_t eq = kv.find('=', pos);
            if(eq != std::string::npos && eq < end)
                MDFNI_SetSetting(kv.substr(pos, eq - pos).c_str(), kv.substr(eq + 1, end - eq - 1).c_str());
            pos = end + 1;
        }
    }

    retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
    if(!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt))
    { lr_log(RETRO_LOG_ERROR,"XRGB8888 not supported\n"); return false; }

    /* Use mednafen global NVFS — same as standalone mednafen.
     * A local NativeVFS would be destroyed after retro_load_game()
     * but mednafen may store this pointer for use during Emulate(). */
    game_info = MDFNI_LoadGame("ss", &NVFS, game->path);
    if(!game_info) { lr_log(RETRO_LOG_ERROR,"Load failed: %s\n",game->path); return false; }

    /* Re-apply options now that the renderer is up. The first call (above)
     * wrote MDFNI_SetSetting entries that MDFNI_LoadGame needed to read; it
     * also enqueued VDP2REND commands, but VDP2REND_Init (called during
     * LoadGame) re-initialises its command queue and resets the render-thread deinterlace mode,
     * so any VDP2-thread options applied before LoadGame are discarded.
     * Re-applying here is idempotent for the MDFNI_SetSetting half and
     * correctly takes effect for the VDP2 half. */
    apply_options();

    /* BIOS skip: build per-game state path from ROM MD5, then try to load it. */
    g_bios_state_saved        = false;
    g_bios_intback_resaved    = false;
    g_bios_service_entered    = false;
    g_bios_state_path.clear();
    g_bios_total_frames       = 0;
    if(g_stv_skip_bios) {
        char md5_hex[33] = {};
        for(int i = 0; i < 16; i++)
            snprintf(md5_hex + i * 2, 3, "%02x", (unsigned char)game_info->MD5[i]);
        md5_hex[32] = '\0';
        g_bios_state_path = save_dir + "/" + md5_hex + "_biosstate.mcs";

        try {
            Mednafen::FileStream st(g_bios_state_path, Mednafen::FileStream::MODE_READ);
            MDFNSS_LoadSM(&st, false);
            g_bios_state_saved = true; /* already cached, no need to re-save */
            lr_log(RETRO_LOG_INFO, "[skip_bios] Loaded cached state: %s\n", g_bios_state_path.c_str());
        } catch(...) {
            /* No cached state yet — will boot through BIOS and auto-save. */
            lr_log(RETRO_LOG_INFO, "[skip_bios] No cached state, booting through BIOS to create it.\n");
        }
    }

    /* Detect Hammer (touchscreen) games — ss.cpp pushes "gun" as first
     * DesiredInput entry for STV_CONTROL_HAMMER titles (Critter Crusher). */
    g_is_hammer = !game_info->DesiredInput.empty()
               && game_info->DesiredInput[0].device_name
               && strcmp(game_info->DesiredInput[0].device_name, "gun") == 0;

    /* Trackball (Hashire Patrol Car family): both player ports stay "gamepad"
     * for buttons; trackball motion rides a side channel into STVIO. The control
     * scheme isn't visible via DesiredInput, so query STVIO directly. */
    g_is_trackball = MDFN_IEN_SS::STVIO_IsTrackball();
    g_is_mahjong = MDFN_IEN_SS::STVIO_IsMahjong();
    memset(g_mahjong_held, 0, sizeof(g_mahjong_held));
    lr_log(RETRO_LOG_INFO, "Input scheme: %s\n",
           g_is_hammer ? "hammer/touchscreen" : (g_is_trackball ? "gamepad+trackball" : g_is_mahjong ? "mahjong panel" : "gamepad"));

    /* Initialize ALL ports declared by the SS module (0..N-1).
     * ST-V has 13 ports (port12 = "builtin"). Without initializing all
     * of them, DPtr[12] stays nullptr → STVIO_TransformInput() crashes
     * with *DPtr[12] dereference on the first Emulate() call.          */
    {
        int nports = (int)game_info->PortInfo.size();
        lr_log(RETRO_LOG_INFO, "SS module has %d input ports\n", nports);
        for(int p = 0; p < nports; p++) {
            MDFNI_SetInput(p, 0);
        }

        if(g_is_hammer) {
            /* Gun type = index 7 in InputDeviceInfoSSVPort (smpc.cpp).
             * STVIO_SetInput only accepts type="gun" for port 0 in HAMMER scheme;
             * gamepad would be silently nulled, disabling all touchscreen input. */
            port_ptr[0] = MDFNI_SetInput(0, 7);
            if(port_ptr[0]) memset(port_ptr[0], 0, 5);
            port_ptr[1] = nullptr;
        } else {
            for(int p = 0; p < 2; p++) {
                port_ptr[p] = MDFNI_SetInput(p, 1);
                if(port_ptr[p]) memset(port_ptr[p], 0, 2);
            }
        }

        /* Port 12 = builtin (type 0) — holds STV Test/Service/Pause */
        int builtin_port = nports - 1;
        builtin_ptr = MDFNI_SetInput(builtin_port, 0);
        if(builtin_ptr) memset(builtin_ptr, 0, 1);
    }


    lr_log(RETRO_LOG_INFO,"Loaded: %s @ %.3fHz\n", game->path,
           (double)game_info->fps/(65536.0*256.0));

    send_input_descriptors();

    /* Signal display rotation from the Display Rotation option (see
     * effective_rotation): Auto follows the game database, an explicit value
     * forces an absolute rotation. Re-sent from retro_run() if it changes. */
    send_rotation();

    /* Memory map — exposes Saturn bus regions so RetroArch's NCI
     * READ_CORE_MEMORY / RetroAchievements can inspect them.
     * All descriptors use the default (blank) addrspace so a plain
     * hex bus address (e.g. "06000000") finds them directly.
     * Storage is uint16 host-byte-order; the BIGENDIAN flag tells the
     * frontend the underlying Saturn bus is big-endian, so byte reads
     * on LE hosts see byte-swapped 16-bit words. */
    {
        using namespace MDFN_IEN_SS;
        static retro_memory_descriptor desc[] = {
            /* SH-2 work RAM, low half (CS0/A-bus) */
            { RETRO_MEMDESC_SYSTEM_RAM | RETRO_MEMDESC_BIGENDIAN,
              nullptr, 0, 0x00200000, 0, 0, 0x100000, nullptr },
            /* Internal SMPC Backup RAM (real bus has open-bus on odd
             * bytes; we expose 32 KB contiguous for debug). */
            { RETRO_MEMDESC_SAVE_RAM   | RETRO_MEMDESC_BIGENDIAN,
              nullptr, 0, 0x00180000, 0, 0, 0x8000,   nullptr },
            /* VDP1 VRAM (512 KB) */
            { RETRO_MEMDESC_VIDEO_RAM  | RETRO_MEMDESC_BIGENDIAN,
              nullptr, 0, 0x05C00000, 0, 0, 0x80000,  nullptr },
            /* VDP1 framebuffer 0 — real bus addr of the display FB
             * region. Note: VDP1 swaps which FB is bus-visible; this
             * descriptor always shows FB[0]. */
            { RETRO_MEMDESC_VIDEO_RAM  | RETRO_MEMDESC_BIGENDIAN,
              nullptr, 0, 0x05C80000, 0, 0, 0x40000,  nullptr },
            /* VDP1 framebuffer 1 — placed in unused bus region just
             * after the real FB (0x05CC0000-0x05D7FFFF is open bus
             * on a real Saturn). */
            { RETRO_MEMDESC_VIDEO_RAM  | RETRO_MEMDESC_BIGENDIAN,
              nullptr, 0, 0x05CC0000, 0, 0, 0x40000,  nullptr },
            /* VDP2 VRAM (512 KB) */
            { RETRO_MEMDESC_VIDEO_RAM  | RETRO_MEMDESC_BIGENDIAN,
              nullptr, 0, 0x05E00000, 0, 0, 0x80000,  nullptr },
            /* VDP2 CRAM (palette, 4 KB) */
            { RETRO_MEMDESC_VIDEO_RAM  | RETRO_MEMDESC_BIGENDIAN,
              nullptr, 0, 0x05F00000, 0, 0, 0x1000,   nullptr },
            /* SH-2 work RAM, high half (CS3/B-bus) — main work RAM */
            { RETRO_MEMDESC_SYSTEM_RAM | RETRO_MEMDESC_BIGENDIAN,
              nullptr, 0, 0x06000000, 0, 0, 0x100000, nullptr },
        };
        desc[0].ptr = SS_GetWorkRAML();
        desc[1].ptr = SS_GetBackupRAM();
        desc[2].ptr = VDP1::VRAM;
        desc[3].ptr = VDP1::FB[0];
        desc[4].ptr = VDP1::FB[1];
        desc[5].ptr = VDP2::GetVRAM();
        desc[6].ptr = VDP2::GetCRAM();
        desc[7].ptr = SS_GetWorkRAMH();

        retro_memory_map mmap = { desc, (unsigned)(sizeof(desc) / sizeof(desc[0])) };
        environ_cb(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &mmap);
    }

    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const struct retro_game_info*, size_t)
{ return false; }

RETRO_API void retro_unload_game(void)
{
    if(game_info) { MDFNI_CloseGame(); game_info = nullptr; }
    port_ptr[0] = port_ptr[1] = nullptr;
    g_is_hammer = false;
    g_is_trackball = false;
    g_is_mahjong = false;
    s_serialize_size = 0;
    g_bios_state_saved        = false;
    g_bios_intback_resaved    = false;
    g_bios_service_entered    = false;
    g_bios_state_path.clear();
}

RETRO_API void retro_reset(void)
{
    if(game_info) MDFNI_Reset();
    /* Nor an operator chord half held when the reset came. */
    g_test_hold.reset();
    g_service_hold.reset();
}

/* MDFN_SS_FRAMESTATS=1: every 300 frames, log the real frame rate (interval
 * between retro_run calls, i.e. what the frontend achieves) and the time spent
 * inside the core. For measuring on target without a profiler. */
static void frame_stats(bool begin)
{
    static int enabled = -1;
    static double t_begin, t_last, core_ms, core_max, wall_ms;
    static unsigned n;
    if(enabled < 0) enabled = getenv("MDFN_SS_FRAMESTATS") != nullptr;
    if(!enabled) return;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    const double now = ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
    if(begin) {
        if(t_last > 0) wall_ms += now - t_last;
        t_last = t_begin = now;
        return;
    }
    const double c = now - t_begin;
    core_ms += c; if(c > core_max) core_max = c;
    if(++n == 300) {
        fprintf(stderr, "[stv framestats] fps=%.2f core_ms=%.2f core_max=%.2f\n", 1000.0 * 299 / wall_ms, core_ms / n, core_max);
        n = 0; core_ms = core_max = wall_ms = 0; t_last = 0;
    }
}

static void apply_cheats(void);

RETRO_API void retro_run(void)
{
    if(!game_info || !surf) return;
    frame_stats(true);
    bool opts = false;
    if(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE,&opts) && opts) {
        apply_options();
        /* The Rotation core option may have changed: re-send rotation and
         * geometry (like Beetle PCE Fast) so it takes effect without a restart. */
        send_rotation();
        if(g_last_w > 0) {
            retro_game_geometry geo = make_geometry(g_last_w, g_last_h);
            environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geo);
        }
    }

    update_input();

    /* Run-ahead / preemptive frames: on throwaway frames the frontend disables
     * audio and/or video via GET_AUDIO_VIDEO_ENABLE: those frames skip the
     * video upload and don't emit duplicate audio. */
    bool skip_frame    = false;
    bool audio_enabled = true;
    {
        int av = ~0;
        if(environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &av)) {
            skip_frame    = !(av & RETRO_AV_ENABLE_VIDEO);
            audio_enabled =  (av & RETRO_AV_ENABLE_AUDIO);
        }
    }

    for(int i = 0; i < FB_H; i++) line_widths[i] = ~0;

    EmulateSpecStruct espec;
    espec.surface         = surf;
    espec.VideoFormatChanged = false;
    espec.DisplayRect     = { 0, 0, 0, 0 };
    espec.LineWidths      = line_widths;
    espec.CustomPalette   = nullptr;
    espec.CustomPaletteNumEntries = 0;
    espec.InterlaceOn     = false;
    espec.InterlaceField  = false;
    espec.skip            = skip_frame ? 1 : 0;
    espec.SoundFormatChanged = false;
    espec.SoundRate       = 44100.0;
    espec.SoundBuf        = audio_buf;
    espec.SoundBufMaxSize = AUDIO_MAX;
    espec.SoundBufSize    = 0;
    espec.SoundBufSize_InternalProcessed = 0;
    espec.SoundBufSize_DriverProcessed   = 0;
    espec.MasterCycles    = 0;
    espec.MasterCycles_InternalProcessed = 0;
    espec.MasterCycles_DriverProcessed   = 0;
    espec.SoundVolume     = g_sound_volume;
    espec.soundmultiplier = 1.0;
    espec.NeedRewind      = false;

    MDFNI_Emulate(&espec);
    apply_cheats();

    if(g_stv_skip_bios && !g_bios_state_path.empty()
       && !(g_bios_state_saved && g_bios_intback_resaved)) {
        const uint32_t intback = MDFN_IEN_SS::SS_GetINTBACKCount();

        if(builtin_ptr && (builtin_ptr[0] & ((1 << 2) | (1 << 3))))
            g_bios_service_entered = true;

        g_bios_total_frames++;

        if(g_bios_service_entered) {
            /* Never capture a state taken from inside the service/test menu. */
        } else if(!g_bios_state_saved && g_bios_total_frames >= BIOS_SKIP_FALLBACK_FRAMES) {
            try {
                Mednafen::FileStream st(g_bios_state_path, Mednafen::FileStream::MODE_WRITE);
                MDFNSS_SaveSM(&st, false, nullptr, nullptr, nullptr);
                lr_log(RETRO_LOG_INFO, "[skip_bios] state saved (frame %d)\n", g_bios_total_frames);
            } catch(...) {
                lr_log(RETRO_LOG_WARN, "[skip_bios] failed to save state\n");
            }
            g_bios_state_saved = true;
        } else if(g_bios_state_saved && !g_bios_intback_resaved && intback > 0) {
            /* Re-save once on first INTBACK — yields a fresher game-start state
             * for games that call INTBACK during attract or first input poll. */
            g_bios_intback_resaved = true;
            try {
                Mednafen::FileStream st(g_bios_state_path, Mednafen::FileStream::MODE_WRITE);
                MDFNSS_SaveSM(&st, false, nullptr, nullptr, nullptr);
                lr_log(RETRO_LOG_INFO, "[skip_bios] state re-saved on INTBACK (frame %d)\n", g_bios_total_frames);
            } catch(...) {
                lr_log(RETRO_LOG_WARN, "[skip_bios] failed to re-save state\n");
            }
        }
    }

    /* Deinterlace handling. Both paths yield a progressive full-height surface
     * — clear InterlaceOn either way so the geometry/video_cb code below sees
     * a single coherent state.
     *   - SW mode (g_deint != null): Process fills the opposite-field rows.
     *   - render-thread modes (g_deint == null): VDP2::SetRenderDeinterlace was set to
     *     true; the renderer already mirrored each scanline at draw time. */
    const bool frame_interlaced = espec.InterlaceOn;
    if(espec.InterlaceOn) {
        if(g_deint && !skip_frame) {
            if(!g_prev_interlaced) g_deint->ClearState();
            g_deint->Process(espec.surface, espec.DisplayRect, espec.LineWidths, espec.InterlaceField);
        }
        /* A skipped frame (never shown) is not deinterlaced, so its field is
         * missing from the history: the next shown frame starts from a clean
         * state (one bobbed frame) instead of blending against a stale field. */
        g_prev_interlaced = !skip_frame;
        espec.InterlaceOn = false;
    } else {
        g_prev_interlaced = false;
    }

    /* Video */
    if(skip_frame) {
        video_cb(NULL, g_last_w > 0 ? g_last_w : 320,
                       g_last_h > 0 ? g_last_h : 224, 0);
    } else {
        const MDFN_Rect &dr = espec.DisplayRect;
        int dw = dr.w, dh = dr.h;
        int dy = dr.y;

        /* The user's slstart/slend (default 8..231) is a 224-line NTSC safe-area
         * crop. When the game switches VDP2 to 240-line mode (e.g. Puyo Puyo
         * Sun) content fills rows 0..239 without borders, so the same window
         * loses 8 pixels top and bottom. For any non-224-NTSC mode (240/256, or
         * PAL), follow the game's actual content area instead. */
        /* Only follow the content area for *non-interlaced* mode switches.
         * GetContentArea reports a single-field height (224/240/256); for an
         * interlaced frame the surface is double-height (e.g. Decathlete's
         * 240-line + interlace = 448) and DisplayRect.h already carries it, so
         * applying the single-field crop here would show only the top half. */
        int content_y, content_h;
        MDFN_IEN_SS::VDP2::GetContentArea(&content_y, &content_h);
        if(!frame_interlaced && (content_y != 8 || content_h != 224)) {
            dy = content_y;
            dh = content_h;
        }

        /* Saturn: per-scanline widths */
        if(dh > 0 && line_widths[dy] != (int32)~0) {
            int mx = 0;
            for(int y=dy; y<dy+dh; y++) if(line_widths[y]>mx) mx=line_widths[y];
            if(mx > 0) dw = mx;
        }
        if(dw<=0) dw=320; if(dh<=0) dh=240;
        /* Clamp garbage transition frames (e.g. 4x224 during VDP2 mode switch). */
        if(dw < 64) dw = (g_last_w >= 64) ? g_last_w : 320;

        /* Both deinterlace paths (renderer-side bob and SW Process) produce a
         * progressive full-height surface — InterlaceOn was cleared above —
         * so dh is the displayable height directly. */
        int display_h = dh;

        /* Like Beetle PCE Fast: immediate SET_GEOMETRY on resolution change. */
        if(dw != g_last_w || display_h != g_last_h) {
            g_last_w = dw; g_last_h = display_h;
            retro_game_geometry geo = make_geometry(dw, display_h);
            environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geo);
        }

        const uint32_t *px = reinterpret_cast<const uint32_t*>(surf->pixels)
            + (uint64_t)dy * surf->pitchinpix + dr.x;
        /* For interlaced frames, we pass the full dh so RA can deinterlace.
         * The pitch stays the same (full framebuffer row stride).            */
        video_cb(px, dw, dh, surf->pitchinpix * sizeof(uint32_t));
    }

    /* Use espec.SoundBuf not audio_buf: mednafen may redirect to its internal buffer.
     * Suppress output on throwaway frames (run-ahead) so they don't emit duplicate audio. */
    if(audio_enabled && espec.SoundBufSize > 0 && audio_batch_cb && espec.SoundBuf)
        audio_batch_cb(espec.SoundBuf, (size_t)espec.SoundBufSize);

    frame_stats(false);
}

RETRO_API size_t retro_serialize_size(void)
{
    if(!game_info) return 0;
    if(!s_serialize_size) {
        try {
            MemoryStream st(8 * 1024 * 1024, false);
            MDFNSS_SaveSM(&st, true);
            s_serialize_size = (size_t)st.size();
            lr_log(RETRO_LOG_INFO, "Serialize size: %zu bytes\n", s_serialize_size);
        } catch(std::exception &e) {
            lr_log(RETRO_LOG_ERROR, "retro_serialize_size failed: %s\n", e.what());
            return 0;
        }
    }
    return s_serialize_size;
}

RETRO_API bool retro_serialize(void *data, size_t size)
{
    if(!game_info || !data) return false;
    try {
        /* Serialize straight into the frontend's buffer: no per-call allocation
         * or copy, which matters when rewind/run-ahead call this every frame.
         * A fixed-size ExtMemStream throws if the state would not fit. */
        ExtMemStream st(data, size);
        MDFNSS_SaveSM(&st, true);
        return true;
    } catch(std::exception &e) {
        lr_log(RETRO_LOG_ERROR, "retro_serialize failed: %s\n", e.what());
        return false;
    }
}

RETRO_API bool retro_unserialize(const void *data, size_t size)
{
    if(!game_info || !data) return false;
    try {
        ExtMemStream st(data, size);
        MDFNSS_LoadSM(&st, true);
        return true;
    } catch(std::exception &e) {
        lr_log(RETRO_LOG_ERROR, "retro_unserialize failed: %s\n", e.what());
        return false;
    }
}

/* Core-handled cheats (RetroArch "emulator" handler): work-RAM writes re-applied after every
 * frame, like a MAME "run" script.  Code = ADDR:VALUE, several joined by '+', all hex; the value
 * width (2, 4 or 8 digits) selects a byte, word or dword write.  ADDR is a Saturn bus address in
 * work RAM (0x00200000-0x002FFFFF or 0x06000000-0x060FFFFF); anything else is ignored.  A leading
 * '!' makes the code one-shot: written once each time the cheat is enabled (MAME "on" scripts,
 * "Finish this round now!").  tools/mame2cht.py converts a MAME cheat XML into this format. */
struct cheat_write { uint32_t addr, val; unsigned len; };
static std::vector<std::vector<cheat_write>> g_cheats;
static std::vector<bool> g_cheat_on;
static std::vector<bool> g_cheat_once;   // one-shot: g_cheat_on is cleared after the first write

static void apply_cheats(void)
{
    for(size_t i = 0; i < g_cheats.size(); i++) {
        if(!g_cheat_on[i]) continue;
        for(const cheat_write& w : g_cheats[i]) {
            uint16_t* ram;
            if((w.addr & 0xFFF00000) == 0x06000000)      ram = MDFN_IEN_SS::SS_GetWorkRAMH();
            else if((w.addr & 0xFFF00000) == 0x00200000) ram = MDFN_IEN_SS::SS_GetWorkRAML();
            else continue;
            const uint32_t off = w.addr & 0xFFFFF;
            if(off + w.len > 0x100000) continue;
            switch(w.len) {
            case 1:  ne16_wbo_be<uint8_t >(ram, off, w.val); break;
            case 2:  ne16_wbo_be<uint16_t>(ram, off, w.val); break;
            default: ne16_wbo_be<uint32_t>(ram, off, w.val); break;
            }
        }
        if(g_cheat_once[i]) g_cheat_on[i] = false;
    }
}

RETRO_API void retro_cheat_reset(void) { g_cheats.clear(); g_cheat_on.clear(); g_cheat_once.clear(); }

RETRO_API void retro_cheat_set(unsigned index, bool enabled, const char* code)
{
    if(g_cheats.size() <= index) {
        g_cheats.resize(index + 1); g_cheat_on.resize(index + 1, false); g_cheat_once.resize(index + 1, false);
    }
    g_cheat_on[index] = enabled;
    g_cheats[index].clear();
    if(!code) return;
    while(*code == ' ') code++;
    g_cheat_once[index] = (*code == '!');
    if(g_cheat_once[index]) code++;
    std::string s;
    for(const char* c = code; *c; c++) {
        if(*c == ' ' || *c == '\t') continue;
        s += (*c == ';' || *c == ',') ? '+' : *c;
    }
    for(size_t p = 0; p < s.size();) {
        size_t e = s.find('+', p); if(e == std::string::npos) e = s.size();
        const std::string tok = s.substr(p, e - p); p = e + 1;
        const size_t colon = tok.find(':');
        if(colon == std::string::npos || colon == 0 || colon + 1 >= tok.size()) {
            lr_log(RETRO_LOG_WARN, "cheat %u: ignoring code '%s' (expected ADDR:VALUE)\n", index, tok.c_str());
            continue;
        }
        const std::string v = tok.substr(colon + 1);
        cheat_write w;
        w.addr = (uint32_t)strtoul(tok.c_str(), nullptr, 16);
        w.val  = (uint32_t)strtoul(v.c_str(), nullptr, 16);
        w.len  = v.size() <= 2 ? 1 : v.size() <= 4 ? 2 : 4;
        g_cheats[index].push_back(w);
    }
}
RETRO_API unsigned retro_get_region(void)
{
    /* From the loaded game's actual refresh rate: ss.region_default is ignored
     * whenever region autodetect is on (the default). */
    if(!game_info) return RETRO_REGION_NTSC;
    return (game_info->fps / (65536.0 * 256.0) < 55.0) ? RETRO_REGION_PAL : RETRO_REGION_NTSC;
}
RETRO_API void *retro_get_memory_data(unsigned id)
{
    if(!initialized) return nullptr;
    switch(id) {
    case RETRO_MEMORY_SYSTEM_RAM: return MDFN_IEN_SS::SS_GetWorkRAMH();
    case RETRO_MEMORY_VIDEO_RAM:  return MDFN_IEN_SS::VDP2::GetVRAM();
    default: return nullptr;
    }
}
RETRO_API size_t retro_get_memory_size(unsigned id)
{
    if(!initialized) return 0;
    switch(id) {
    case RETRO_MEMORY_SYSTEM_RAM: return 1024 * 1024;  /* WorkRAMH */
    case RETRO_MEMORY_VIDEO_RAM:  return 512 * 1024;   /* VDP2 VRAM */
    default: return 0;
    }
}
/* Each game has one fixed input layout, set up in retro_load_game (two gamepads,
 * or the gun on port 0 for touchscreen titles); STVIO rejects anything else and
 * would silently null the port, so the frontend's device choice is ignored. */
RETRO_API void retro_set_controller_port_device(unsigned, unsigned)
{
}
