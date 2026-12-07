// SPDX-License-Identifier: GPL-3.0-or-later
//
// Table-driven Korg M1 143-byte Program parameter map for Arturia MiniLab 3
// 6 Deep Edit modules x 2 sub-pages x 8 encoders = 96 mapped parameters.

#ifndef ZEPHYR_M1_PARAM_MAP_HPP
#define ZEPHYR_M1_PARAM_MAP_HPP

#include <cstdint>

namespace zm1 {

enum class OscFocus : uint8_t {
    Both = 0,
    Osc1 = 1,
    Osc2 = 2,
};

enum class ParamScope : uint8_t {
    Global = 0, // Direct byte offset in 143-byte program
    Osc,        // Relative offset 0..39 inside OSC1 (63) and/or OSC2 (103)
    Fx1,        // Direct byte offset inside FX block (38..62)
    Fx2,        // Direct byte offset inside FX block (38..62)
};

enum class ParamFmt : uint8_t {
    Unsigned = 0,
    Signed,
    Multisound,
    OscMode,
    Octave,
    OnOff,
    MgWave,
    FxType,
    FxRouting,
};

struct M1ParamDesc {
    const char *name;
    uint8_t     offset;
    int8_t      min_val;
    int8_t      max_val;
    uint8_t     mask;   // 0 = full byte; non-zero = bitmask inside byte
    uint8_t     shift;  // right-shift for masked bitfield
    ParamScope  scope;
    ParamFmt    fmt;
};

struct M1EditPage {
    const char  *title;
    M1ParamDesc  knobs[8];
};

inline constexpr uint8_t kM1Osc1Base = 63;
inline constexpr uint8_t kM1Osc2Base = 103;
inline constexpr uint8_t kM1FxBase   = 38;
inline constexpr uint8_t kM1FxEnd    = 63; // exclusive

inline constexpr const char *kOscFocusTags[3] = {
    "BOTH",
    "OSC1",
    "OSC2",
};

inline constexpr const char *kOscModeNames[3] = {
    "Single",
    "Double",
    "Drums",
};

inline constexpr const char *kMgWaveNames[4] = {
    "Triangle",
    "Saw Up",
    "Saw Down",
    "Square",
};

inline constexpr const char *kFxTypeNames[34] = {
    "00 Hall",
    "01 Ens Hall",
    "02 Conc Hall",
    "03 Room",
    "04 Lrg Room",
    "05 Live Stg",
    "06 EarlyRef1",
    "07 EarlyRef2",
    "08 EarlyRef3",
    "09 St Delay",
    "10 Cross Dly",
    "11 St Chrs1",
    "12 St Chrs2",
    "13 St Flng1",
    "14 St Flng2",
    "15 St Phsr1",
    "16 St Phsr2",
    "17 Tremolo",
    "18 Auto Pan",
    "19 Para EQ",
    "20 Overdrive",
    "21 Distort",
    "22 Exciter",
    "23 Symphonic",
    "24 RotarySpk",
    "25 Dly/Hall",
    "26 Dly/Room",
    "27 Dly/ER",
    "28 Dly/Chrs",
    "29 Dly/Flng",
    "30 Dly/Phsr",
    "31 Dly/Ovdr",
    "32 Dly/Dist",
    "33 No Effect",
};

inline constexpr uint8_t kSubPagesPerModule = 2;

// Indexed by (static_cast<uint8_t>(layer) - 1) for layers 1..6:
// 0 = EditOsc, 1 = EditVdf, 2 = EditVda, 3 = EditLfo, 4 = EditMfx1, 5 = EditMfx2
inline constexpr M1EditPage kEditPages[6][kSubPagesPerModule] = {
    // 0: EditOsc
    {
        {
            "P1/2: Wave/Tune",
            {
                {"OSC1 Wave",   12,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Multisound},
                {"OSC2 Wave",   14,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Multisound},
                {"OSC Mode",    10,   0,   2, 0x00, 0, ParamScope::Global, ParamFmt::OscMode},
                {"OSC1 Oct",    13,  -1,   1, 0x00, 0, ParamScope::Global, ParamFmt::Octave},
                {"OSC2 Oct",    15,  -1,   1, 0x00, 0, ParamScope::Global, ParamFmt::Octave},
                {"OSC2 Intvl",  16, -12,  12, 0x00, 0, ParamScope::Global, ParamFmt::Signed},
                {"OSC2 Detune", 17, -50,  50, 0x00, 0, ParamScope::Global, ParamFmt::Signed},
                {"OSC2 Delay",  18,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
            }
        },
        {
            "P2/2: Pitch EG",
            {
                {"PEG StartL",   0, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
                {"PEG Atk T",    1,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"PEG Atk L",    2, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
                {"PEG Dec T",    3,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"PEG Rel T",    4,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"PEG Rel L",    5, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
                {"Mono Mode",   11,   0,   1, 0x01, 0, ParamScope::Global, ParamFmt::OnOff},
                {"Hold Mode",   11,   0,   1, 0x02, 1, ParamScope::Global, ParamFmt::OnOff},
            }
        },
    },
    // 1: EditVdf
    {
        {
            "P1/2: Filter",
            {
                {"VDF Cutoff",   8,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDF EG Int",  11,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDF KeyTrk",  10, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
                {"VDF KeyCnt",   9,   0, 127, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDF VelInt",  14, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
                {"VDF EGVelT",  13,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDF EGKbdT",  12,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDA Level",   23,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
            }
        },
        {
            "P2/2: VDF EG",
            {
                {"VDF Atk T",   15,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDF Atk L",   16, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
                {"VDF Dec T",   17,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDF BrkPt",   18, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
                {"VDF Slp T",   19,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDF Sus L",   20, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
                {"VDF Rel T",   21,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDF Rel L",   22, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
            }
        },
    },
    // 2: EditVda
    {
        {
            "P1/2: Amp/Vel",
            {
                {"VDA Level",   23,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDA VelInt",  26, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
                {"VDA KeyTrk",  25, -99,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Signed},
                {"VDA KeyCnt",  24,   0, 127, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDA EGVelT",  28,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDA EGKbdT",  27,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"OSC1 Level",  86,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
                {"OSC2 Level", 126,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
            }
        },
        {
            "P2/2: VDA EG",
            {
                {"VDA Atk T",   29,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDA Atk L",   30,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDA Dec T",   31,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDA BrkPt",   32,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDA Slp T",   33,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDA Sus L",   34,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDA Rel T",   35,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
                {"VDF Cutoff",   8,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
            }
        },
    },
    // 3: EditLfo
    {
        {
            "P1/2: Pitch/VDF",
            {
                {"PMG Wave",    19,   0,   3, 0x03, 0, ParamScope::Global, ParamFmt::MgWave},
                {"PMG Freq",    20,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
                {"PMG Delay",   21,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
                {"PMG Depth",   22,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
                {"CMG Wave",    23,   0,   3, 0x03, 0, ParamScope::Global, ParamFmt::MgWave},
                {"CMG Freq",    24,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
                {"CMG Delay",   25,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
                {"CMG Depth",   26,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
            }
        },
        {
            "P2/2: AT / Joy",
            {
                {"AT Pitch",    27, -12,  12, 0x00, 0, ParamScope::Global, ParamFmt::Signed},
                {"AT Cutoff",   29, -99,  99, 0x00, 0, ParamScope::Global, ParamFmt::Signed},
                {"AT Amp",      31, -99,  99, 0x00, 0, ParamScope::Global, ParamFmt::Signed},
                {"AT PMG",      28,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
                {"JS Bend",     32, -12,  12, 0x00, 0, ParamScope::Global, ParamFmt::Signed},
                {"JS VDF Swp",  33, -99,  99, 0x00, 0, ParamScope::Global, ParamFmt::Signed},
                {"JS PMG Int",  34,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
                {"JS CMG Int",  36,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
            }
        },
    },
    // 4: EditMfx1
    {
        {
            "P1/2: MFX1 Main",
            {
                {"MFX1 Type",   38,   0,  33, 0x00, 0, ParamScope::Fx1,    ParamFmt::FxType},
                {"MFX1 On",     46,   0,   1, 0x03, 0, ParamScope::Fx1,    ParamFmt::OnOff},
                {"MFX1 Wet L",  40,   0, 100, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
                {"MFX1 Wet R",  41,   0, 100, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
                {"MFX1 P1",     47,   0,  99, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
                {"MFX1 P2",     48,   0,  99, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
                {"MFX1 P3",     49,   0,  99, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
                {"MFX1 P4",     50,   0,  99, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
            }
        },
        {
            "P2/2: MFX1 Par",
            {
                {"MFX1 P5",     51,   0,  99, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
                {"MFX1 P6",     52,   0,  99, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
                {"MFX1 EQ Hi",  53, -12,  12, 0x00, 0, ParamScope::Fx1,    ParamFmt::Signed},
                {"MFX1 EQ Lo",  54, -12,  12, 0x00, 0, ParamScope::Fx1,    ParamFmt::Signed},
                {"FX Routing",  46,   0,   1, 0x10, 4, ParamScope::Fx1,    ParamFmt::FxRouting},
                {"Out3 Pan",    44,   0, 101, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
                {"Out4 Pan",    45,   0, 101, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
                {"MFX1 Type",   38,   0,  33, 0x00, 0, ParamScope::Fx1,    ParamFmt::FxType},
            }
        },
    },
    // 5: EditMfx2
    {
        {
            "P1/2: MFX2 Main",
            {
                {"MFX2 Type",   39,   0,  33, 0x00, 0, ParamScope::Fx2,    ParamFmt::FxType},
                {"MFX2 On",     46,   0,   1, 0x0C, 2, ParamScope::Fx2,    ParamFmt::OnOff},
                {"MFX2 Wet L",  42,   0, 100, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
                {"MFX2 Wet R",  43,   0, 100, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
                {"MFX2 P1",     55,   0,  99, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
                {"MFX2 P2",     56,   0,  99, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
                {"MFX2 P3",     57,   0,  99, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
                {"MFX2 P4",     58,   0,  99, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
            }
        },
        {
            "P2/2: MFX2 Par",
            {
                {"MFX2 P5",     59,   0,  99, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
                {"MFX2 P6",     60,   0,  99, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
                {"MFX2 EQ Hi",  61, -12,  12, 0x00, 0, ParamScope::Fx2,    ParamFmt::Signed},
                {"MFX2 EQ Lo",  62, -12,  12, 0x00, 0, ParamScope::Fx2,    ParamFmt::Signed},
                {"FX Routing",  46,   0,   1, 0x10, 4, ParamScope::Fx2,    ParamFmt::FxRouting},
                {"Out3 Pan",    44,   0, 101, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
                {"Out4 Pan",    45,   0, 101, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
                {"MFX2 Type",   39,   0,  33, 0x00, 0, ParamScope::Fx2,    ParamFmt::FxType},
            }
        },
    },
};

} // namespace zm1

#endif // ZEPHYR_M1_PARAM_MAP_HPP
