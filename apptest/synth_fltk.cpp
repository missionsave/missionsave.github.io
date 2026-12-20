#include <alsa/asoundlib.h>

#include <FL/Fl.H>
#include <FL/Fl_Window.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Value_Slider.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/fl_draw.H>
#include <FL/fl_ask.H>

#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <chrono>
#include <vector>
#include <string>
#include <fstream>
#include <sstream>
#include <atomic>
#include <thread>
#include <mutex>
#include <algorithm>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum SliderParamId {
    PARAM_FREQ_L = 0,
    PARAM_FREQ_R,
    PARAM_AMP_L,
    PARAM_AMP_R,
    PARAM_HARM2,
    PARAM_HARM3,
    PARAM_NOISE,
    PARAM_ATTACK,
    PARAM_DECAY,
    PARAM_SUSTAIN,
    PARAM_PITCH_DROP
};

struct SynthPreset {
    std::string id;
    std::string name;
    double freqL, freqR;
    double ampL, ampR;
    double harm2, harm3, noise;
    double attack, decay, sustain, pitchDrop;
    bool isDrone;
};

struct PatternStep {
    bool isRest = false;
    double freqHz = 440.0;
    double beats = 1.0;
};

struct ScheduledEvent {
    std::string presetId;
    int presetIndex;
    double rateHz;
    double durationSec;
    double startSec;
    double nextHitSec;
    int droneVoiceIdx;
    bool finished;

    bool hasPattern = false;
    std::vector<PatternStep> pattern;
    size_t patternCursor = 0;
};

struct ActiveVoice {
    bool active = false;
    bool releasing = false;
    std::string presetId;
    double freqL = 440.0, freqR = 440.0;
    double ampL = 0.5, ampR = 0.5;
    double harm2 = 0.0, harm3 = 0.0, noise = 0.0;
    double attack = 0.01, decay = 0.2, sustain = 0.0, pitchDrop = 0.0;
    bool isDrone = false;
    double holdRemainingSec = -1.0;
    double phaseL = 0.0, phaseR = 0.0;
    double envLevel = 0.0;
    double noteTime = 0.0;
    int envStage = 0;
};

struct VisualSnapshot {
    double activeFreqL = 440.0;
    double activeFreqR = 440.0;
    double energyL = 0.0;
    double energyR = 0.0;
    double harm2 = 0.0;
    double harm3 = 0.0;
    double noise = 0.0;
    int activeVoices = 0;
};

struct AudioState {
    std::atomic<double> freqL{440.0};
    std::atomic<double> freqR{440.0};
    std::atomic<double> ampL{0.5};
    std::atomic<double> ampR{0.5};
    std::atomic<double> harm2{0.0};
    std::atomic<double> harm3{0.0};
    std::atomic<double> noise{0.0};
    std::atomic<double> attack{0.05};
    std::atomic<double> decay{0.3};
    std::atomic<double> sustain{0.7};
    std::atomic<double> pitchDrop{0.0};
    std::atomic<bool> isDrone{true};
    std::atomic<bool> isPlaying{false};
    std::atomic<bool> running{true};
    std::atomic<bool> alsaOk{false};

    std::mutex mtx;
    std::vector<ActiveVoice> voices;
    int manualDroneIdx = -1;

    std::vector<ScheduledEvent> seqEvents;
    bool seqActive = false;
    double seqElapsed = 0.0;

    VisualSnapshot visSnap;
};

AudioState g_audio;
std::vector<SynthPreset> g_presets;
std::vector<SynthPreset> g_defaultPresets;
std::atomic<bool> g_seqUiActive{false};
const char* PRESET_FILE = "presets.txt";
const char* SEQUENCE_FILE = "sequence.txt";

Fl_Hold_Browser* browserPresets;
Fl_Input* inputPresetName;
Fl_Multiline_Input* inputSequence;
Fl_Value_Slider *sliderFreqL, *sliderFreqR;
Fl_Value_Slider *sliderAmpL, *sliderAmpR;
Fl_Value_Slider *sliderHarm2, *sliderHarm3, *sliderNoise;
Fl_Value_Slider *sliderAttack, *sliderDecay, *sliderSustain, *sliderPitchDrop;
Fl_Button *btnPlayStop, *btnTrigger, *btnDroneMode, *btnRunSeq, *btnResetPreset, *btnExportMp3, *btnExportYt;

static void render_fractal_rgb_buffer(
    std::vector<unsigned char>& rgb,
    int w,
    int h,
    double timeSec,
    const VisualSnapshot& snap
) {
    rgb.assign((size_t)w * (size_t)h * 3, 0);

    double fNormL = std::clamp(std::log2(std::max(10.0, snap.activeFreqL) / 55.0) / 5.0, 0.0, 1.0);
    double fNormR = std::clamp(std::log2(std::max(10.0, snap.activeFreqR) / 55.0) / 5.0, 0.0, 1.0);
    double ampBoost = std::clamp((snap.energyL + snap.energyR) * 0.75, 0.12, 1.25);

    unsigned char bgR = (unsigned char)std::clamp(8.0 + fNormL * 14.0 * ampBoost, 6.0, 36.0);
    unsigned char bgG = (unsigned char)std::clamp(10.0 + (1.0 - std::abs(fNormL - fNormR)) * 16.0 * ampBoost, 8.0, 38.0);
    unsigned char bgB = (unsigned char)std::clamp(18.0 + fNormR * 24.0 * ampBoost, 14.0, 56.0);

    for (int y = 0; y < h; ++y) {
        double vGrad = (double)y / (double)std::max(1, h - 1);
        for (int x = 0; x < w; ++x) {
            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3;
            rgb[idx + 0] = (unsigned char)std::clamp((double)bgR * (1.0 - 0.35 * vGrad), 0.0, 255.0);
            rgb[idx + 1] = (unsigned char)std::clamp((double)bgG * (1.0 + 0.15 * (1.0 - vGrad)), 0.0, 255.0);
            rgb[idx + 2] = (unsigned char)std::clamp((double)bgB * (1.0 + 0.25 * vGrad), 0.0, 255.0);
        }
    }

    auto plotDot = [&](int px, int py, int rad, unsigned char r, unsigned char g, unsigned char b) {
        for (int dy = -rad; dy <= rad; ++dy) {
            int yy = py + dy;
            if (yy < 0 || yy >= h) continue;
            for (int dx = -rad; dx <= rad; ++dx) {
                int xx = px + dx;
                if (xx < 0 || xx >= w) continue;
                int dist2 = dx * dx + dy * dy;
                if (dist2 > rad * rad) continue;
                double falloff = 1.0 - std::sqrt((double)dist2) / (double)(rad + 1);
                size_t idx = ((size_t)yy * (size_t)w + (size_t)xx) * 3;
                rgb[idx + 0] = (unsigned char)std::clamp((double)rgb[idx + 0] + r * falloff, 0.0, 255.0);
                rgb[idx + 1] = (unsigned char)std::clamp((double)rgb[idx + 1] + g * falloff, 0.0, 255.0);
                rgb[idx + 2] = (unsigned char)std::clamp((double)rgb[idx + 2] + b * falloff, 0.0, 255.0);
            }
        }
    };

    double cx = w * 0.5;
    double cy = h * 0.5;
    double scale = std::min(w, h) * 0.38;

    double ratioA = 1.0 + std::round(snap.activeFreqL / 110.0);
    double ratioB = 1.0 + std::round(snap.activeFreqR / 110.0) + snap.harm2 * 2.0;
    double phaseShift = timeSec * (1.2 + fNormL * 2.5) + snap.harm3 * M_PI;
    double rotAngle = timeSec * (0.35 + fNormR * 0.8);
    double cosR = std::cos(rotAngle);
    double sinR = std::sin(rotAngle);

    int iterCount = 420 + (int)(std::clamp(snap.energyL + snap.energyR, 0.0, 1.5) * 480.0);
    double zx = 0.15 * std::cos(timeSec * 0.9);
    double zy = 0.15 * std::sin(timeSec * 0.7);
    double foldParam = 0.42 + 0.18 * std::sin(timeSec * 0.5 + snap.harm2 * 3.0);

    for (int k = 0; k < iterCount; ++k) {
        double t = (double)k / (double)std::max(1, iterCount);
        double ang = t * 2.0 * M_PI * (2.0 + ratioA * 0.25) + phaseShift;

        double nx = zx * zx - zy * zy + foldParam * std::cos(ang + snap.activeFreqL * 0.01);
        double ny = 2.0 * zx * zy + foldParam * std::sin(ang * (1.0 + snap.harm3) + snap.activeFreqR * 0.01);
        if (nx * nx + ny * ny > 4.0) {
            nx = std::tanh(nx * 0.65);
            ny = std::tanh(ny * 0.65);
        }
        zx = nx;
        zy = ny;

        double hx = std::sin(ratioA * t * 2.0 * M_PI + phaseShift) * (0.65 + 0.35 * snap.energyL);
        double hy = std::sin(ratioB * t * 2.0 * M_PI + phaseShift * 0.5 + snap.harm2 * 2.0) * (0.65 + 0.35 * snap.energyR);

        double mx = 0.55 * zx + 0.45 * hx;
        double my = 0.55 * zy + 0.45 * hy;

        if (snap.noise > 0.01) {
            double jx = std::sin((double)k * 12.9898 + timeSec * 19.0) * snap.noise * 0.14;
            double jy = std::cos((double)k * 78.233 + timeSec * 23.0) * snap.noise * 0.14;
            mx += jx;
            my += jy;
        }

        double rx = mx * cosR - my * sinR;
        double ry = mx * sinR + my * cosR;

        int px = (int)std::lround(cx + rx * scale);
        int py = (int)std::lround(cy + ry * scale);

        double hueMix = std::clamp(0.5 + 0.5 * std::sin(t * 6.28318 + fNormL * 4.0 - fNormR * 3.0), 0.0, 1.0);
        unsigned char cr = (unsigned char)std::clamp((40.0 + 200.0 * hueMix) * (0.35 + 0.85 * ampBoost), 0.0, 255.0);
        unsigned char cg = (unsigned char)std::clamp((70.0 + 170.0 * (1.0 - std::abs(hueMix - 0.5) * 2.0)) * (0.35 + 0.85 * ampBoost), 0.0, 255.0);
        unsigned char cb = (unsigned char)std::clamp((90.0 + 165.0 * (1.0 - hueMix)) * (0.35 + 0.85 * ampBoost), 0.0, 255.0);

        int rad = (snap.energyL + snap.energyR > 0.45) ? 2 : 1;
        plotDot(px, py, rad, cr, cg, cb);
    }

    int petals = 6 + (int)std::round(snap.harm2 * 8.0 + snap.harm3 * 6.0);
    int ringPts = 140;
    for (int i = 0; i < ringPts; ++i) {
        double a = ((double)i / (double)ringPts) * 2.0 * M_PI + timeSec * 0.6;
        double mod = 0.72 + 0.22 * std::cos(petals * a - timeSec * 2.2) + 0.08 * std::sin(a * 3.0 + snap.activeFreqL * 0.02);
        double radNorm = mod * (0.35 + 0.45 * ampBoost);
        double px0 = std::cos(a) * radNorm;
        double py0 = std::sin(a) * radNorm;
        double rx = px0 * cosR - py0 * sinR;
        double ry = px0 * sinR + py0 * cosR;
        int px = (int)std::lround(cx + rx * scale);
        int py = (int)std::lround(cy + ry * scale);
        plotDot(px, py, 1, 130, 220, 255);
    }
}

class FractalVisor : public Fl_Box {
public:
    FractalVisor(int X, int Y, int W, int H, const char* L = nullptr)
        : Fl_Box(X, Y, W, H, L) {
        box(FL_FLAT_BOX);
        color(FL_BLACK);
    }

    void draw() override {
        VisualSnapshot snap;
        double tSec = 0.0;
        {
            std::lock_guard<std::mutex> lock(g_audio.mtx);
            snap = g_audio.visSnap;
            if (g_audio.seqActive) {
                tSec = g_audio.seqElapsed;
            } else {
                static const auto startClock = std::chrono::steady_clock::now();
                auto now = std::chrono::steady_clock::now();
                tSec = std::chrono::duration<double>(now - startClock).count();
            }
        }

        int ww = std::max(1, w());
        int hh = std::max(1, h());
        render_fractal_rgb_buffer(m_rgb, ww, hh, tSec, snap);
        fl_draw_image(m_rgb.data(), x(), y(), ww, hh, 3, ww * 3);

        fl_color(FL_DARK3);
        fl_rect(x(), y(), ww, hh);
    }

private:
    std::vector<unsigned char> m_rgb;
};

FractalVisor* g_visor = nullptr;

static int get_selected_preset_index() {
    int line = browserPresets ? browserPresets->value() : 0;
    if (line < 1 || line > (int)g_presets.size()) return 0;
    return line - 1;
}

static int find_preset_index_by_id(const std::string& id) {
    for (int i = 0; i < (int)g_presets.size(); ++i) {
        if (g_presets[i].id == id) return i;
    }
    return -1;
}

static std::string next_variant_id(const std::string& baseId) {
    std::string root = baseId;
    size_t dot = root.find('.');
    if (dot != std::string::npos) {
        root = root.substr(0, dot);
    }
    int suffix = 1;
    while (true) {
        std::string cand = root + "." + std::to_string(suffix);
        if (find_preset_index_by_id(cand) == -1) return cand;
        ++suffix;
    }
}

static std::string next_integer_id() {
    int maxInt = 0;
    for (const auto& p : g_presets) {
        if (p.id.find('.') == std::string::npos && !p.id.empty()) {
            bool allDig = true;
            for (char c : p.id) {
                if (!std::isdigit((unsigned char)c)) { allDig = false; break; }
            }
            if (allDig) {
                int v = std::stoi(p.id);
                if (v > maxInt) maxInt = v;
            }
        }
    }
    return std::to_string(maxInt + 1);
}

static void apply_single_param_to_voice(ActiveVoice& v, int paramId, double val) {
    switch (paramId) {
        case PARAM_FREQ_L:     v.freqL = val; break;
        case PARAM_FREQ_R:     v.freqR = val; break;
        case PARAM_AMP_L:      v.ampL = val; break;
        case PARAM_AMP_R:      v.ampR = val; break;
        case PARAM_HARM2:      v.harm2 = val; break;
        case PARAM_HARM3:      v.harm3 = val; break;
        case PARAM_NOISE:      v.noise = val; break;
        case PARAM_ATTACK:     v.attack = val; break;
        case PARAM_DECAY:      v.decay = val; break;
        case PARAM_SUSTAIN:    v.sustain = val; break;
        case PARAM_PITCH_DROP: v.pitchDrop = val; break;
        default: break;
    }
}

static void apply_single_param_to_preset(SynthPreset& p, int paramId, double val) {
    switch (paramId) {
        case PARAM_FREQ_L:     p.freqL = val; break;
        case PARAM_FREQ_R:     p.freqR = val; break;
        case PARAM_AMP_L:      p.ampL = val; break;
        case PARAM_AMP_R:      p.ampR = val; break;
        case PARAM_HARM2:      p.harm2 = val; break;
        case PARAM_HARM3:      p.harm3 = val; break;
        case PARAM_NOISE:      p.noise = val; break;
        case PARAM_ATTACK:     p.attack = val; break;
        case PARAM_DECAY:      p.decay = val; break;
        case PARAM_SUSTAIN:    p.sustain = val; break;
        case PARAM_PITCH_DROP: p.pitchDrop = val; break;
        default: break;
    }
}

static void sync_voice_to_preset_locked(ActiveVoice& v, const SynthPreset& p) {
    v.ampL = p.ampL;
    v.ampR = p.ampR;
    v.harm2 = p.harm2;
    v.harm3 = p.harm3;
    v.noise = p.noise;
    v.attack = p.attack;
    v.decay = p.decay;
    v.sustain = p.sustain;
    v.pitchDrop = p.pitchDrop;
    v.isDrone = p.isDrone;
    if (v.holdRemainingSec < 0.0) {
        v.freqL = p.freqL;
        v.freqR = p.freqR;
    }
}

static void init_voice_params(ActiveVoice& v, const SynthPreset& p, const std::string& pId, bool restartPhase, double overrideFreqHz = -1.0, double holdSec = -1.0) {
    v.active = true;
    v.releasing = false;
    v.presetId = pId;

    if (overrideFreqHz > 0.0) {
        double stereoRatio = (p.freqL > 0.0) ? (p.freqR / p.freqL) : 1.0;
        v.freqL = overrideFreqHz;
        v.freqR = overrideFreqHz * stereoRatio;
    } else {
        v.freqL = p.freqL;
        v.freqR = p.freqR;
    }

    v.ampL = p.ampL;
    v.ampR = p.ampR;
    v.harm2 = p.harm2;
    v.harm3 = p.harm3;
    v.noise = p.noise;
    v.attack = p.attack;
    v.decay = p.decay;
    v.sustain = p.sustain;
    v.pitchDrop = p.pitchDrop;
    v.isDrone = (holdSec > 0.0) ? true : p.isDrone;
    v.holdRemainingSec = holdSec;
    v.noteTime = 0.0;
    v.envStage = 1;
    if (restartPhase) {
        v.phaseL = 0.0;
        v.phaseR = 0.0;
        v.envLevel = 0.0;
    }
}

static int alloc_voice_locked() {
    for (int i = 0; i < (int)g_audio.voices.size(); ++i) {
        if (!g_audio.voices[i].active) return i;
    }
    for (int i = 0; i < (int)g_audio.voices.size(); ++i) {
        if (g_audio.voices[i].releasing) return i;
    }
    return 0;
}

void spawn_manual_voice(bool fromStreamToggle) {
    SynthPreset cur{
        "", "Manual",
        sliderFreqL->value(), sliderFreqR->value(),
        sliderAmpL->value(), sliderAmpR->value(),
        sliderHarm2->value(), sliderHarm3->value(), sliderNoise->value(),
        sliderAttack->value(), sliderDecay->value(), sliderSustain->value(),
        sliderPitchDrop->value(), btnDroneMode->value() == 1
    };

    std::lock_guard<std::mutex> lock(g_audio.mtx);
    if (cur.isDrone) {
        if (fromStreamToggle && g_audio.manualDroneIdx >= 0 && g_audio.manualDroneIdx < (int)g_audio.voices.size()) {
            init_voice_params(g_audio.voices[g_audio.manualDroneIdx], cur, "", false);
            return;
        }
        int idx = alloc_voice_locked();
        init_voice_params(g_audio.voices[idx], cur, "", true);
        g_audio.manualDroneIdx = idx;
    } else {
        int idx = alloc_voice_locked();
        init_voice_params(g_audio.voices[idx], cur, "", true);
    }
}

void release_manual_drone() {
    std::lock_guard<std::mutex> lock(g_audio.mtx);
    if (g_audio.manualDroneIdx >= 0 && g_audio.manualDroneIdx < (int)g_audio.voices.size()) {
        ActiveVoice& v = g_audio.voices[g_audio.manualDroneIdx];
        v.releasing = true;
        v.isDrone = false;
        v.envStage = 2;
        g_audio.manualDroneIdx = -1;
    }
}

static void step_sequence_period_in(
    bool& seqActive,
    double& seqElapsed,
    std::vector<ScheduledEvent>& seqEvents,
    std::vector<ActiveVoice>& voices,
    double periodSec
) {
    if (!seqActive) return;

    seqElapsed += periodSec;
    bool anyActiveOrPending = false;

    for (auto& ev : seqEvents) {
        if (ev.finished) continue;
        anyActiveOrPending = true;

        double endSec = ev.startSec + ev.durationSec;
        if (seqElapsed < ev.startSec) {
            continue;
        }

        int curIdx = find_preset_index_by_id(ev.presetId);
        if (curIdx < 0) curIdx = ev.presetIndex;
        if (curIdx < 0 || curIdx >= (int)g_presets.size()) {
            ev.finished = true;
            continue;
        }
        const SynthPreset& p = g_presets[curIdx];
        double beatDurSec = 1.0 / ev.rateHz;

        auto allocVoiceLocal = [&]() -> int {
            for (int i = 0; i < (int)voices.size(); ++i) {
                if (!voices[i].active) return i;
            }
            for (int i = 0; i < (int)voices.size(); ++i) {
                if (voices[i].releasing) return i;
            }
            return 0;
        };

        while (ev.nextHitSec <= seqElapsed && ev.nextHitSec <= endSec + 1e-9) {
            if (ev.hasPattern && !ev.pattern.empty()) {
                const PatternStep& step = ev.pattern[ev.patternCursor];
                double stepDurSec = step.beats * beatDurSec;
                double remainingTotal = endSec - ev.nextHitSec;
                if (stepDurSec > remainingTotal && remainingTotal > 0.0) {
                    stepDurSec = remainingTotal;
                }

                if (ev.droneVoiceIdx >= 0 && ev.droneVoiceIdx < (int)voices.size()) {
                    ActiveVoice& prev = voices[ev.droneVoiceIdx];
                    if (prev.active) {
                        prev.releasing = true;
                        prev.isDrone = false;
                        prev.envStage = 2;
                    }
                    ev.droneVoiceIdx = -1;
                }

                if (!step.isRest && stepDurSec > 0.001) {
                    int vIdx = allocVoiceLocal();
                    double hold = p.isDrone ? std::max(0.01, stepDurSec * 0.96) : -1.0;
                    init_voice_params(voices[vIdx], p, p.id, true, step.freqHz, hold);
                    if (p.isDrone) ev.droneVoiceIdx = vIdx;
                }

                ev.nextHitSec += step.beats * beatDurSec;
                ev.patternCursor = (ev.patternCursor + 1) % ev.pattern.size();
            } else {
                if (p.isDrone) {
                    if (ev.droneVoiceIdx >= 0 && ev.droneVoiceIdx < (int)voices.size()) {
                        ActiveVoice& prev = voices[ev.droneVoiceIdx];
                        if (prev.active) {
                            prev.releasing = true;
                            prev.isDrone = false;
                            prev.envStage = 2;
                        }
                    }
                    int vIdx = allocVoiceLocal();
                    init_voice_params(voices[vIdx], p, p.id, true);
                    ev.droneVoiceIdx = vIdx;
                } else {
                    int vIdx = allocVoiceLocal();
                    init_voice_params(voices[vIdx], p, p.id, true);
                }
                ev.nextHitSec += beatDurSec;
            }
        }

        if (seqElapsed >= endSec) {
            if (ev.droneVoiceIdx >= 0 && ev.droneVoiceIdx < (int)voices.size()) {
                ActiveVoice& v = voices[ev.droneVoiceIdx];
                v.releasing = true;
                v.isDrone = false;
                v.envStage = 2;
            }
            ev.droneVoiceIdx = -1;
            ev.finished = true;
        }
    }

    if (!anyActiveOrPending) {
        seqActive = false;
    }
}

static void step_sequence_period_locked(double periodSec) {
    if (!g_audio.seqActive) return;
    step_sequence_period_in(g_audio.seqActive, g_audio.seqElapsed, g_audio.seqEvents, g_audio.voices, periodSec);
    if (!g_audio.seqActive) {
        g_seqUiActive.store(false);
    }
}

static void step_voice(ActiveVoice& v, double dt, double& outL, double& outR) {
    if (!v.active) return;

    if (v.holdRemainingSec > 0.0) {
        v.holdRemainingSec -= dt;
        if (v.holdRemainingSec <= 0.0) {
            v.holdRemainingSec = -1.0;
            v.releasing = true;
            v.isDrone = false;
            v.envStage = 2;
        }
    }

    double atk = std::max(0.002, v.attack);
    double dec = v.releasing ? 0.04 : std::max(0.01, v.decay);
    double sus = v.sustain;

    if (v.envStage == 1) {
        v.envLevel += dt / atk;
        if (v.envLevel >= 1.0) {
            v.envLevel = 1.0;
            v.envStage = 2;
        }
    } else if (v.envStage == 2) {
        double target = (v.isDrone && !v.releasing) ? sus : 0.0;
        if (v.envLevel > target) {
            v.envLevel -= std::max(0.0001, (1.0 - target)) * (dt / dec);
            if (v.envLevel <= target) {
                v.envLevel = target;
                v.envStage = (v.isDrone && !v.releasing) ? 3 : 0;
            }
        } else {
            v.envLevel += (target - v.envLevel) * (dt / dec);
            if (std::abs(v.envLevel - target) < 0.001) {
                v.envLevel = target;
                v.envStage = (v.isDrone && !v.releasing) ? 3 : 0;
            }
        }
    } else if (v.envStage == 3 && (!v.isDrone || v.releasing)) {
        v.envStage = 2;
    }

    if (v.envStage == 0 && v.envLevel <= 0.0005) {
        v.envLevel = 0.0;
        v.active = false;
        v.releasing = false;
        v.presetId.clear();
        return;
    }

    double pitchMult = 1.0 + v.pitchDrop * std::exp(-v.noteTime * 25.0);
    v.noteTime += dt;

    double fL = v.freqL * pitchMult;
    double fR = v.freqR * pitchMult;

    double norm = 1.0 + v.harm2 + v.harm3;
    double sigL = (std::sin(v.phaseL) +
                   v.harm2 * std::sin(2.0 * v.phaseL) +
                   v.harm3 * std::sin(3.0 * v.phaseL)) / norm;

    double sigR = (std::sin(v.phaseR) +
                   v.harm2 * std::sin(2.0 * v.phaseR) +
                   v.harm3 * std::sin(3.0 * v.phaseR)) / norm;

    if (v.noise > 0.0) {
        double w = ((double)std::rand() / RAND_MAX) * 2.0 - 1.0;
        sigL = sigL * (1.0 - v.noise) + w * v.noise;
        sigR = sigR * (1.0 - v.noise) + w * v.noise;
    }

    outL += sigL * v.envLevel * v.ampL * 0.85;
    outR += sigR * v.envLevel * v.ampR * 0.85;

    v.phaseL += 2.0 * M_PI * fL * dt;
    v.phaseR += 2.0 * M_PI * fR * dt;
    if (v.phaseL >= 2.0 * M_PI) v.phaseL -= 2.0 * M_PI;
    if (v.phaseR >= 2.0 * M_PI) v.phaseR -= 2.0 * M_PI;
}

static VisualSnapshot compute_visual_snapshot(const std::vector<ActiveVoice>& voices) {
    VisualSnapshot s;
    double sumFL = 0.0, sumFR = 0.0, weight = 0.0;
    double sumH2 = 0.0, sumH3 = 0.0, sumNoise = 0.0;
    int count = 0;

    for (const auto& v : voices) {
        if (!v.active) continue;
        ++count;
        double eL = v.envLevel * v.ampL;
        double eR = v.envLevel * v.ampR;
        s.energyL += eL;
        s.energyR += eR;
        double w = std::max(0.05, v.envLevel * (v.ampL + v.ampR) * 0.5);
        sumFL += v.freqL * w;
        sumFR += v.freqR * w;
        sumH2 += v.harm2 * w;
        sumH3 += v.harm3 * w;
        sumNoise += v.noise * w;
        weight += w;
    }

    s.activeVoices = count;
    if (weight > 0.0) {
        s.activeFreqL = sumFL / weight;
        s.activeFreqR = sumFR / weight;
        s.harm2 = sumH2 / weight;
        s.harm3 = sumH3 / weight;
        s.noise = sumNoise / weight;
    } else {
        s.activeFreqL = g_audio.freqL.load();
        s.activeFreqR = g_audio.freqR.load();
        s.harm2 = g_audio.harm2.load();
        s.harm3 = g_audio.harm3.load();
        s.noise = g_audio.noise.load();
    }

    s.energyL = std::clamp(s.energyL, 0.0, 1.5);
    s.energyR = std::clamp(s.energyR, 0.0, 1.5);
    return s;
}

void audio_thread_func() {
    const unsigned int sampleRate = 44100;
    const snd_pcm_uframes_t periodFrames = 256;
    snd_pcm_t* pcm = nullptr;

    {
        std::lock_guard<std::mutex> lock(g_audio.mtx);
        g_audio.voices.resize(32);
    }

    int err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        std::fprintf(stderr, "ALSA snd_pcm_open erro: %s\n", snd_strerror(err));
        return;
    }

    err = snd_pcm_set_params(
        pcm,
        SND_PCM_FORMAT_FLOAT_LE,
        SND_PCM_ACCESS_RW_INTERLEAVED,
        2,
        sampleRate,
        1,
        50000
    );
    if (err < 0) {
        std::fprintf(stderr, "ALSA snd_pcm_set_params erro: %s\n", snd_strerror(err));
        snd_pcm_close(pcm);
        return;
    }

    g_audio.alsaOk.store(true);

    std::vector<float> buf(periodFrames * 2, 0.0f);
    const double dt = 1.0 / (double)sampleRate;
    const double periodSec = (double)periodFrames / (double)sampleRate;

    while (g_audio.running.load()) {
        {
            std::lock_guard<std::mutex> lock(g_audio.mtx);
            step_sequence_period_locked(periodSec);

            for (snd_pcm_uframes_t i = 0; i < periodFrames; ++i) {
                double mixL = 0.0;
                double mixR = 0.0;

                for (auto& v : g_audio.voices) {
                    if (v.active) step_voice(v, dt, mixL, mixR);
                }

                mixL = std::clamp(mixL, -0.95, 0.95);
                mixR = std::clamp(mixR, -0.95, 0.95);
                buf[i * 2] = (float)mixL;
                buf[i * 2 + 1] = (float)mixR;
            }

            g_audio.visSnap = compute_visual_snapshot(g_audio.voices);
        }

        snd_pcm_sframes_t written = snd_pcm_writei(pcm, buf.data(), periodFrames);
        if (written < 0) {
            snd_pcm_recover(pcm, (int)written, 1);
        }
    }

    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
}

void save_sequence_to_disk(const std::string& text) {
    std::ofstream file(SEQUENCE_FILE);
    if (!file.is_open()) return;
    file << text;
}

std::string load_sequence_from_disk() {
    std::ifstream file(SEQUENCE_FILE);
    if (!file.is_open()) return "p8(2 16 0 [G — — (G-A) . F# Bb C' C,])";
    std::ostringstream ss;
    ss << file.rdbuf();
    std::string content = ss.str();
    return content.empty() ? std::string("p8(2 16 0 [G — — (G-A) . F# Bb C' C,])") : content;
}

static bool note_letter_to_semitone(char c, int& semi) {
    switch (std::toupper((unsigned char)c)) {
        case 'C': semi = 0; return true;
        case 'D': semi = 2; return true;
        case 'E': semi = 4; return true;
        case 'F': semi = 5; return true;
        case 'G': semi = 7; return true;
        case 'A': semi = 9; return true;
        case 'B': semi = 11; return true;
        default: return false;
    }
}

static double midi_to_freq(int midiNote) {
    return 440.0 * std::pow(2.0, (midiNote - 69) / 12.0);
}

static bool parse_single_note_token(const std::string& s, size_t& idx, double& outFreq, std::string& errMsg) {
    if (idx >= s.size()) return false;
    int semi = 0;
    if (!note_letter_to_semitone(s[idx], semi)) {
        errMsg = std::string("Nota invalida: '") + s[idx] + "'";
        return false;
    }
    ++idx;

    if (idx < s.size()) {
        if (s[idx] == '#') {
            semi += 1;
            ++idx;
        } else if (s[idx] == 'b') {
            semi -= 1;
            ++idx;
        }
    }

    int octave = 4;
    while (idx < s.size() && (s[idx] == '\'' || s[idx] == ',')) {
        if (s[idx] == '\'') octave += 1;
        else if (s[idx] == ',') octave -= 1;
        ++idx;
    }

    int midi = (octave + 1) * 12 + semi;
    outFreq = midi_to_freq(midi);
    return true;
}

static bool consume_hold_dash(const std::string& s, size_t& idx) {
    if (idx >= s.size()) return false;
    if (s[idx] == '-') {
        ++idx;
        if (idx < s.size() && s[idx] == '-') ++idx;
        return true;
    }
    if (idx + 2 < s.size() &&
        (unsigned char)s[idx] == 0xE2 &&
        (unsigned char)s[idx + 1] == 0x80 &&
        ((unsigned char)s[idx + 2] == 0x94 || (unsigned char)s[idx + 2] == 0x93)) {
        idx += 3;
        return true;
    }
    return false;
}

static bool parse_pattern_bracket(const std::string& pat, std::vector<PatternStep>& steps, std::string& errMsg) {
    steps.clear();
    size_t i = 0;
    const size_t n = pat.size();

    while (i < n) {
        while (i < n && std::isspace((unsigned char)pat[i])) ++i;
        if (i >= n) break;

        if (pat[i] == '.') {
            steps.push_back({true, 0.0, 1.0});
            ++i;
            continue;
        }

        if (consume_hold_dash(pat, i)) {
            if (steps.empty() || steps.back().isRest) {
                errMsg = "Simbolo '—' sem nota anterior para prolongar.";
                return false;
            }
            steps.back().beats += 1.0;
            continue;
        }

        if (pat[i] == '(') {
            ++i;
            size_t closeP = pat.find(')', i);
            if (closeP == std::string::npos) {
                errMsg = "Falta ')' no grupo de notas rapidas dentro de [ ].";
                return false;
            }
            std::string sub = pat.substr(i, closeP - i);
            std::vector<PatternStep> subNotes;
            size_t j = 0;
            while (j < sub.size()) {
                while (j < sub.size() && (std::isspace((unsigned char)sub[j]) || sub[j] == '-' || sub[j] == ',')) {
                    ++j;
                }
                if (j >= sub.size()) break;
                if (sub[j] == '.') {
                    subNotes.push_back({true, 0.0, 1.0});
                    ++j;
                } else {
                    double f = 0.0;
                    if (!parse_single_note_token(sub, j, f, errMsg)) return false;
                    subNotes.push_back({false, f, 1.0});
                }
            }
            if (subNotes.empty()) {
                errMsg = "Grupo () vazio dentro de [ ].";
                return false;
            }
            double beatShare = 1.0 / (double)subNotes.size();
            for (auto& sn : subNotes) {
                sn.beats = beatShare;
                steps.push_back(sn);
            }
            i = closeP + 1;
            continue;
        }

        double freq = 0.0;
        if (!parse_single_note_token(pat, i, freq, errMsg)) {
            return false;
        }
        steps.push_back({false, freq, 1.0});
    }

    if (steps.empty()) {
        errMsg = "Padrao [ ] vazio.";
        return false;
    }
    return true;
}

bool parse_sequence_text(const std::string& text, std::vector<ScheduledEvent>& out, std::string& errMsg) {
    out.clear();
    size_t i = 0;
    const size_t n = text.size();

    while (i < n) {
        while (i < n && std::isspace((unsigned char)text[i])) ++i;
        if (i >= n) break;

        if (text[i] != 'p' && text[i] != 'P') {
            errMsg = "Esperado 'p' (ex: p9(2 16 0 [G — — (G-A) . F# Bb C' C,]) p9.1(1 16 0)).";
            return false;
        }
        ++i;

        size_t idStart = i;
        while (i < n && (std::isdigit((unsigned char)text[i]) || text[i] == '.')) ++i;
        if (i == idStart) {
            errMsg = "ID de preset invalido apos 'p'.";
            return false;
        }
        std::string tokenId = text.substr(idStart, i - idStart);
        int pIdx = find_preset_index_by_id(tokenId);
        if (pIdx < 0) {
            bool allDig = !tokenId.empty();
            for (char c : tokenId) {
                if (!std::isdigit((unsigned char)c)) { allDig = false; break; }
            }
            if (allDig) {
                int idx1 = std::stoi(tokenId);
                if (idx1 >= 1 && idx1 <= (int)g_presets.size()) {
                    pIdx = idx1 - 1;
                }
            }
        }
        if (pIdx < 0 || pIdx >= (int)g_presets.size()) {
            errMsg = "Preset p" + tokenId + " nao encontrado na lista.";
            return false;
        }

        while (i < n && std::isspace((unsigned char)text[i])) ++i;
        if (i >= n || text[i] != '(') {
            errMsg = "Esperado '(' apos p" + tokenId + ".";
            return false;
        }
        ++i;

        int depth = 1;
        size_t closePos = i;
        while (closePos < n && depth > 0) {
            if (text[closePos] == '(') ++depth;
            else if (text[closePos] == ')') --depth;
            if (depth > 0) ++closePos;
        }
        if (depth != 0) {
            errMsg = "Falta ')' de fecho em p" + tokenId + ".";
            return false;
        }

        std::string inside = text.substr(i, closePos - i);
        std::string numericPart = inside;
        std::string bracketPart;
        bool hasBracket = false;

        size_t openBr = inside.find('[');
        if (openBr != std::string::npos) {
            size_t closeBr = inside.rfind(']');
            if (closeBr == std::string::npos || closeBr < openBr) {
                errMsg = "Falta ']' de fecho no 4o parametro de p" + tokenId + ".";
                return false;
            }
            numericPart = inside.substr(0, openBr);
            bracketPart = inside.substr(openBr + 1, closeBr - openBr - 1);
            hasBracket = true;
        }

        for (char& c : numericPart) {
            if (c == ',') c = ' ';
        }

        std::stringstream ss(numericPart);
        double rate = 0.0, dur = 0.0, start = 0.0;
        if (!(ss >> rate >> dur >> start)) {
            errMsg = "Parametros invalidos dentro de p" + tokenId + "(vezes duracao inicio [notas]).";
            return false;
        }
        if (rate <= 0.0 || dur <= 0.0 || start < 0.0) {
            errMsg = "Valores devem ter vezes > 0, duracao > 0 e inicio >= 0.";
            return false;
        }

        ScheduledEvent ev;
        ev.presetId = g_presets[pIdx].id;
        ev.presetIndex = pIdx;
        ev.rateHz = rate;
        ev.durationSec = dur;
        ev.startSec = start;
        ev.nextHitSec = start;
        ev.droneVoiceIdx = -1;
        ev.finished = false;
        ev.hasPattern = hasBracket;
        ev.patternCursor = 0;

        if (hasBracket) {
            if (!parse_pattern_bracket(bracketPart, ev.pattern, errMsg)) {
                return false;
            }
        }

        out.push_back(std::move(ev));
        i = closePos + 1;
    }

    if (out.empty()) {
        errMsg = "Nenhuma interpretacao encontrada na caixa de texto.";
        return false;
    }
    return true;
}

static bool command_exists(const char* cmd) {
    std::string probe = std::string("command -v ") + cmd + " >/dev/null 2>&1";
    return std::system(probe.c_str()) == 0;
}

static std::string shell_escape_single(const std::string& path) {
    std::string out = "'";
    for (char c : path) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

static std::string ensure_extension(const std::string& path, const std::string& extWithDot) {
    if (path.size() >= extWithDot.size()) {
        std::string tail = path.substr(path.size() - extWithDot.size());
        for (size_t i = 0; i < tail.size(); ++i) {
            tail[i] = (char)std::tolower((unsigned char)tail[i]);
        }
        if (tail == extWithDot) return path;
    }
    return path + extWithDot;
}

static bool render_and_encode_mp3_320k(const std::string& seqText, const std::string& outMp3Path, std::string& errMsg) {
    bool hasLame = command_exists("lame");
    bool hasFfmpeg = command_exists("ffmpeg");
    if (!hasLame && !hasFfmpeg) {
        errMsg = "Instala 'lame' ou 'ffmpeg' para exportar MP3 (ex: sudo apt install lame).";
        return false;
    }

    std::vector<ScheduledEvent> events;
    double totalSec = 2.5;
    bool useSequence = false;

    std::string trimmed = seqText;
    trimmed.erase(trimmed.begin(), std::find_if(trimmed.begin(), trimmed.end(), [](unsigned char ch) { return !std::isspace(ch); }));
    trimmed.erase(std::find_if(trimmed.rbegin(), trimmed.rend(), [](unsigned char ch) { return !std::isspace(ch); }).base(), trimmed.end());

    if (!trimmed.empty()) {
        if (!parse_sequence_text(trimmed, events, errMsg)) {
            return false;
        }
        double maxEnd = 0.5;
        for (const auto& ev : events) {
            maxEnd = std::max(maxEnd, ev.startSec + ev.durationSec);
        }
        totalSec = std::max(1.0, maxEnd + 0.5);
        useSequence = true;
    }

    const unsigned int sampleRate = 44100;
    const size_t periodFrames = 256;
    const double dt = 1.0 / (double)sampleRate;
    const size_t totalFrames = (size_t)std::ceil(totalSec * (double)sampleRate);

    std::vector<ActiveVoice> renderVoices(32);
    bool renderSeqActive = false;
    double renderSeqElapsed = 0.0;

    if (useSequence) {
        renderSeqActive = true;
        renderSeqElapsed = 0.0;
    } else {
        SynthPreset cur{
            "", "Manual",
            sliderFreqL->value(), sliderFreqR->value(),
            sliderAmpL->value(), sliderAmpR->value(),
            sliderHarm2->value(), sliderHarm3->value(), sliderNoise->value(),
            sliderAttack->value(), sliderDecay->value(), sliderSustain->value(),
            sliderPitchDrop->value(), btnDroneMode->value() == 1
        };
        init_voice_params(renderVoices[0], cur, "", true);
        if (cur.isDrone) {
            renderVoices[0].holdRemainingSec = std::max(0.2, totalSec - 0.35);
        }
    }

    std::string cmd;
    std::string escapedPath = shell_escape_single(outMp3Path);
    if (hasLame) {
        cmd = "lame --silent -r -s 44.1 --bitwidth 32 --signed --little-endian -m j -b 320 - " + escapedPath;
    } else {
        cmd = "ffmpeg -loglevel error -y -f f32le -ar 44100 -ac 2 -i pipe:0 -codec:a libmp3lame -b:a 320k " + escapedPath;
    }

    FILE* pipe = popen(cmd.c_str(), "w");
    if (!pipe) {
        errMsg = "Falha ao abrir processo codificador de MP3.";
        return false;
    }

    std::srand(42);
    std::vector<float> pcmBlock(periodFrames * 2, 0.0f);
    size_t producedFrames = 0;

    while (producedFrames < totalFrames) {
        size_t blockFrames = std::min(periodFrames, totalFrames - producedFrames);
        double blockPeriodSec = (double)blockFrames / (double)sampleRate;

        if (useSequence && renderSeqActive) {
            step_sequence_period_in(renderSeqActive, renderSeqElapsed, events, renderVoices, blockPeriodSec);
        }

        for (size_t i = 0; i < blockFrames; ++i) {
            double mixL = 0.0;
            double mixR = 0.0;
            for (auto& v : renderVoices) {
                if (v.active) step_voice(v, dt, mixL, mixR);
            }
            mixL = std::clamp(mixL, -0.95, 0.95);
            mixR = std::clamp(mixR, -0.95, 0.95);
            pcmBlock[i * 2] = (float)mixL;
            pcmBlock[i * 2 + 1] = (float)mixR;
        }

        size_t writtenFloats = std::fwrite(pcmBlock.data(), sizeof(float), blockFrames * 2, pipe);
        if (writtenFloats != blockFrames * 2) {
            pclose(pipe);
            errMsg = "Erro durante o envio de audio para o codificador MP3.";
            return false;
        }
        producedFrames += blockFrames;
    }

    int status = pclose(pipe);
    if (status != 0) {
        errMsg = "O codificador MP3 devolveu erro (codigo " + std::to_string(status) + ").";
        return false;
    }

    return true;
}

static bool render_and_encode_youtube_mp4(const std::string& seqText, const std::string& outMp4Path, std::string& errMsg) {
    if (!command_exists("ffmpeg")) {
        errMsg = "Instala 'ffmpeg' para exportar video compativel com o YouTube (ex: sudo apt install ffmpeg).";
        return false;
    }

    std::vector<ScheduledEvent> events;
    double totalSec = 4.0;
    bool useSequence = false;

    std::string trimmed = seqText;
    trimmed.erase(trimmed.begin(), std::find_if(trimmed.begin(), trimmed.end(), [](unsigned char ch) { return !std::isspace(ch); }));
    trimmed.erase(std::find_if(trimmed.rbegin(), trimmed.rend(), [](unsigned char ch) { return !std::isspace(ch); }).base(), trimmed.end());

    if (!trimmed.empty()) {
        if (!parse_sequence_text(trimmed, events, errMsg)) {
            return false;
        }
        double maxEnd = 1.0;
        for (const auto& ev : events) {
            maxEnd = std::max(maxEnd, ev.startSec + ev.durationSec);
        }
        totalSec = std::max(1.0, maxEnd + 0.5);
        useSequence = true;
    }

    const int vidW = 1280;
    const int vidH = 720;
    const int fps = 30;
    const unsigned int sampleRate = 44100;
    const double dt = 1.0 / (double)sampleRate;
    const size_t totalAudioFrames = (size_t)std::ceil(totalSec * (double)sampleRate);
    const size_t totalVideoFrames = (size_t)std::ceil(totalSec * (double)fps);

    char tmpAudioTpl[] = "/tmp/synth_yt_audio_XXXXXX.raw";
    int fd = mkstemps(tmpAudioTpl, 4);
    if (fd < 0) {
        errMsg = "Nao foi possivel criar ficheiro temporario de audio.";
        return false;
    }
    FILE* rawAudioFile = fdopen(fd, "wb");
    if (!rawAudioFile) {
        close(fd);
        errMsg = "Falha ao abrir ficheiro temporario de audio.";
        return false;
    }

    std::vector<ActiveVoice> renderVoices(32);
    bool renderSeqActive = false;
    double renderSeqElapsed = 0.0;

    if (useSequence) {
        renderSeqActive = true;
        renderSeqElapsed = 0.0;
    } else {
        SynthPreset cur{
            "", "Manual",
            sliderFreqL->value(), sliderFreqR->value(),
            sliderAmpL->value(), sliderAmpR->value(),
            sliderHarm2->value(), sliderHarm3->value(), sliderNoise->value(),
            sliderAttack->value(), sliderDecay->value(), sliderSustain->value(),
            sliderPitchDrop->value(), btnDroneMode->value() == 1
        };
        init_voice_params(renderVoices[0], cur, "", true);
        if (cur.isDrone) {
            renderVoices[0].holdRemainingSec = std::max(0.2, totalSec - 0.35);
        }
    }

    std::srand(42);
    const size_t blockFrames = 256;
    std::vector<float> pcmBlock(blockFrames * 2, 0.0f);
    std::vector<VisualSnapshot> frameSnaps(totalVideoFrames);

    size_t producedFrames = 0;
    size_t nextSnapIdx = 0;

    while (producedFrames < totalAudioFrames) {
        size_t nFrames = std::min(blockFrames, totalAudioFrames - producedFrames);
        double blockPeriodSec = (double)nFrames / (double)sampleRate;

        if (useSequence && renderSeqActive) {
            step_sequence_period_in(renderSeqActive, renderSeqElapsed, events, renderVoices, blockPeriodSec);
        }

        for (size_t i = 0; i < nFrames; ++i) {
            double mixL = 0.0;
            double mixR = 0.0;
            for (auto& v : renderVoices) {
                if (v.active) step_voice(v, dt, mixL, mixR);
            }
            mixL = std::clamp(mixL, -0.95, 0.95);
            mixR = std::clamp(mixR, -0.95, 0.95);
            pcmBlock[i * 2] = (float)mixL;
            pcmBlock[i * 2 + 1] = (float)mixR;

            size_t curFrameAbs = producedFrames + i;
            double curTimeSec = (double)curFrameAbs / (double)sampleRate;
            size_t targetSnap = (size_t)std::floor(curTimeSec * (double)fps);
            while (nextSnapIdx <= targetSnap && nextSnapIdx < totalVideoFrames) {
                frameSnaps[nextSnapIdx] = compute_visual_snapshot(renderVoices);
                ++nextSnapIdx;
            }
        }

        if (std::fwrite(pcmBlock.data(), sizeof(float), nFrames * 2, rawAudioFile) != nFrames * 2) {
            std::fclose(rawAudioFile);
            std::remove(tmpAudioTpl);
            errMsg = "Erro ao escrever audio temporario para o video.";
            return false;
        }
        producedFrames += nFrames;
    }

    while (nextSnapIdx < totalVideoFrames) {
        frameSnaps[nextSnapIdx] = compute_visual_snapshot(renderVoices);
        ++nextSnapIdx;
    }

    std::fclose(rawAudioFile);

    std::string cmd =
        "ffmpeg -loglevel error -y "
        "-f rawvideo -pixel_format rgb24 -video_size " + std::to_string(vidW) + "x" + std::to_string(vidH) +
        " -framerate " + std::to_string(fps) + " -i pipe:0 "
        "-f f32le -ar 44100 -ac 2 -i " + shell_escape_single(tmpAudioTpl) + " "
        "-c:v libx264 -profile:v high -level 4.0 -pix_fmt yuv420p -crf 18 -preset medium -r " + std::to_string(fps) + " "
        "-c:a aac -b:a 320k -ar 44100 -ac 2 "
        "-movflags +faststart " + shell_escape_single(outMp4Path);

    FILE* vidPipe = popen(cmd.c_str(), "w");
    if (!vidPipe) {
        std::remove(tmpAudioTpl);
        errMsg = "Falha ao iniciar ffmpeg para codificar o video MP4.";
        return false;
    }

    std::vector<unsigned char> frameRgb;
    for (size_t fIdx = 0; fIdx < totalVideoFrames; ++fIdx) {
        double tSec = (double)fIdx / (double)fps;
        render_fractal_rgb_buffer(frameRgb, vidW, vidH, tSec, frameSnaps[fIdx]);
        size_t written = std::fwrite(frameRgb.data(), 1, frameRgb.size(), vidPipe);
        if (written != frameRgb.size()) {
            pclose(vidPipe);
            std::remove(tmpAudioTpl);
            errMsg = "Erro ao enviar frames de video para o ffmpeg.";
            return false;
        }
    }

    int status = pclose(vidPipe);
    std::remove(tmpAudioTpl);

    if (status != 0) {
        errMsg = "O ffmpeg devolveu erro ao gerar o MP4 (codigo " + std::to_string(status) + ").";
        return false;
    }

    return true;
}

void seq_ui_poll_cb(void*) {
    if (g_visor) g_visor->redraw();
    if (!g_seqUiActive.load()) {
        btnRunSeq->label("Executar Sequencia");
        btnRunSeq->color(FL_BACKGROUND_COLOR);
        btnRunSeq->redraw();
        return;
    }
    Fl::repeat_timeout(0.033, seq_ui_poll_cb);
}

void visor_idle_poll_cb(void*) {
    if (g_visor && (g_audio.isPlaying.load() || g_seqUiActive.load())) {
        g_visor->redraw();
    }
    Fl::repeat_timeout(0.033, visor_idle_poll_cb);
}

void init_default_presets() {
    g_defaultPresets = {
        {"1",  "Bateria - Bumbo (Kick)",      55.0,  55.0,  0.90, 0.90, 0.12, 0.00, 0.04, 0.002, 0.24, 0.00, 3.60, false},
        {"2",  "Bateria - Tarola (Snare)",    180.0, 185.0, 0.80, 0.80, 0.20, 0.10, 0.76, 0.002, 0.20, 0.00, 0.85, false},
        {"3",  "Bateria - Prato (Hi-Hat)",    800.0, 820.0, 0.58, 0.58, 0.45, 0.50, 0.95, 0.001, 0.08, 0.00, 0.00, false},
        {"4",  "Baixo Sintetizado (Sub)",     65.4,  65.8,  0.85, 0.85, 0.50, 0.22, 0.00, 0.015, 0.35, 0.75, 0.00, true},
        {"5",  "Baixo Fretless / Warm",       110.0, 110.6, 0.78, 0.78, 0.35, 0.18, 0.01, 0.060, 0.30, 0.70, 0.00, true},
        {"6",  "Clarinete / Palheta",         261.6, 262.5, 0.72, 0.72, 0.06, 0.68, 0.04, 0.070, 0.18, 0.82, 0.00, true},
        {"7",  "Oboe / Sopros Duplos",        440.0, 441.5, 0.70, 0.70, 0.42, 0.58, 0.06, 0.060, 0.22, 0.80, 0.00, true},
        {"8",  "Flauta Transversal",          523.2, 525.0, 0.76, 0.76, 0.25, 0.05, 0.13, 0.110, 0.24, 0.85, 0.00, true},
        {"9",  "Flauta Pan (Sopro Stereo)",   587.3, 590.0, 0.80, 0.66, 0.15, 0.02, 0.23, 0.140, 0.28, 0.80, 0.00, true},
        {"10", "Flauta Doce / Recorder",     698.5, 699.5, 0.72, 0.72, 0.12, 0.02, 0.07, 0.050, 0.16, 0.86, 0.00, true},
        {"11", "Cordas / Violino Solo",      440.0, 442.2, 0.74, 0.74, 0.48, 0.32, 0.03, 0.180, 0.35, 0.85, 0.00, true},
        {"12", "Guitarra / Pluck Sintetico", 196.0, 196.8, 0.78, 0.78, 0.55, 0.30, 0.02, 0.004, 0.38, 0.18, 0.00, true},
        {"13", "Pad Atmosferico Stereo",     220.0, 329.6, 0.65, 0.65, 0.30, 0.20, 0.04, 0.550, 0.75, 0.90, 0.00, true},
        {"14", "Sino / Metal Harmonico",     880.0, 884.0, 0.68, 0.68, 0.62, 0.48, 0.01, 0.003, 0.95, 0.12, 0.00, true}
    };
    g_presets = g_defaultPresets;
}

void save_presets_to_disk() {
    std::ofstream file(PRESET_FILE);
    if (!file.is_open()) return;
    for (const auto& p : g_presets) {
        file << p.id << "|" << p.name << "|" << p.freqL << "|" << p.freqR << "|"
             << p.ampL << "|" << p.ampR << "|" << p.harm2 << "|"
             << p.harm3 << "|" << p.noise << "|" << p.attack << "|"
             << p.decay << "|" << p.sustain << "|" << p.pitchDrop << "|"
             << (p.isDrone ? 1 : 0) << "\n";
    }
}

void load_presets_from_disk() {
    init_default_presets();
    std::ifstream file(PRESET_FILE);
    if (!file.is_open()) {
        save_presets_to_disk();
        return;
    }
    std::vector<SynthPreset> loaded;
    std::string line;
    int autoIdx = 1;
    while (std::getline(file, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string item;
        std::vector<std::string> tok;
        while (std::getline(ss, item, '|')) tok.push_back(item);
        if (tok.size() == 14) {
            loaded.push_back({
                tok[0], tok[1], std::stod(tok[2]), std::stod(tok[3]),
                std::stod(tok[4]), std::stod(tok[5]), std::stod(tok[6]),
                std::stod(tok[7]), std::stod(tok[8]), std::stod(tok[9]),
                std::stod(tok[10]), std::stod(tok[11]), std::stod(tok[12]),
                std::stoi(tok[13]) != 0
            });
        } else if (tok.size() == 13) {
            loaded.push_back({
                std::to_string(autoIdx++), tok[0], std::stod(tok[1]), std::stod(tok[2]),
                std::stod(tok[3]), std::stod(tok[4]), std::stod(tok[5]),
                std::stod(tok[6]), std::stod(tok[7]), std::stod(tok[8]),
                std::stod(tok[9]), std::stod(tok[10]), std::stod(tok[11]),
                std::stoi(tok[12]) != 0
            });
        }
    }
    if (!loaded.empty()) {
        g_presets = std::move(loaded);
    }
}

void refresh_preset_browser(int selectIdx) {
    if (!browserPresets) return;
    browserPresets->clear();
    for (const auto& p : g_presets) {
        std::string row = "p" + p.id + " — " + p.name;
        browserPresets->add(row.c_str());
    }
    if (!g_presets.empty()) {
        int clamped = std::clamp(selectIdx, 0, (int)g_presets.size() - 1);
        browserPresets->select(clamped + 1);
    }
}

void apply_preset(int idx) {
    if (idx < 0 || idx >= (int)g_presets.size()) return;
    const auto& p = g_presets[idx];

    sliderFreqL->value(p.freqL);
    sliderFreqR->value(p.freqR);
    sliderAmpL->value(p.ampL);
    sliderAmpR->value(p.ampR);
    sliderHarm2->value(p.harm2);
    sliderHarm3->value(p.harm3);
    sliderNoise->value(p.noise);
    sliderAttack->value(p.attack);
    sliderDecay->value(p.decay);
    sliderSustain->value(p.sustain);
    sliderPitchDrop->value(p.pitchDrop);
    btnDroneMode->value(p.isDrone ? 1 : 0);
    btnDroneMode->label(p.isDrone ? "Modo: Continuo (Sopro/Corda)" : "Modo: Percussivo (Bateria)");

    g_audio.freqL.store(p.freqL);
    g_audio.freqR.store(p.freqR);
    g_audio.ampL.store(p.ampL);
    g_audio.ampR.store(p.ampR);
    g_audio.harm2.store(p.harm2);
    g_audio.harm3.store(p.harm3);
    g_audio.noise.store(p.noise);
    g_audio.attack.store(p.attack);
    g_audio.decay.store(p.decay);
    g_audio.sustain.store(p.sustain);
    g_audio.pitchDrop.store(p.pitchDrop);
    g_audio.isDrone.store(p.isDrone);

    inputPresetName->value(p.name.c_str());
    if (g_visor) g_visor->redraw();
}

void cb_reset_preset(Fl_Widget*, void*) {
    int idx = get_selected_preset_index();
    if (idx < 0 || idx >= (int)g_presets.size()) return;

    SynthPreset resetTarget = g_presets[idx];
    for (const auto& dp : g_defaultPresets) {
        if (dp.id == g_presets[idx].id) {
            resetTarget = dp;
            break;
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_audio.mtx);
        g_presets[idx] = resetTarget;
        for (auto& v : g_audio.voices) {
            if (v.active && v.presetId == resetTarget.id) {
                sync_voice_to_preset_locked(v, resetTarget);
            }
        }
    }

    save_presets_to_disk();
    refresh_preset_browser(idx);
    apply_preset(idx);
    fl_message("Preset p%s reposto!", resetTarget.id.c_str());
}

void cb_slider(Fl_Widget* w, void* userData) {
    Fl_Value_Slider* s = (Fl_Value_Slider*)w;
    int paramId = (int)(intptr_t)userData;
    double val = s->value();
    int selIdx = get_selected_preset_index();

    g_audio.freqL.store(sliderFreqL->value());
    g_audio.freqR.store(sliderFreqR->value());
    g_audio.ampL.store(sliderAmpL->value());
    g_audio.ampR.store(sliderAmpR->value());
    g_audio.harm2.store(sliderHarm2->value());
    g_audio.harm3.store(sliderHarm3->value());
    g_audio.noise.store(sliderNoise->value());
    g_audio.attack.store(sliderAttack->value());
    g_audio.decay.store(sliderDecay->value());
    g_audio.sustain.store(sliderSustain->value());
    g_audio.pitchDrop.store(sliderPitchDrop->value());

    std::lock_guard<std::mutex> lock(g_audio.mtx);
    std::string targetId;
    if (selIdx >= 0 && selIdx < (int)g_presets.size()) {
        apply_single_param_to_preset(g_presets[selIdx], paramId, val);
        targetId = g_presets[selIdx].id;
    }

    for (auto& v : g_audio.voices) {
        if (!v.active) continue;
        if (!targetId.empty() && v.presetId == targetId) {
            apply_single_param_to_voice(v, paramId, val);
        }
    }
    if (g_audio.isPlaying.load() && g_audio.manualDroneIdx >= 0 && g_audio.manualDroneIdx < (int)g_audio.voices.size()) {
        ActiveVoice& mv = g_audio.voices[g_audio.manualDroneIdx];
        if (mv.active && mv.presetId.empty()) {
            apply_single_param_to_voice(mv, paramId, val);
        }
    }
    if (g_visor) g_visor->redraw();
}

void cb_drone_toggle(Fl_Widget* w, void*) {
    Fl_Button* btn = (Fl_Button*)w;
    bool drone = (btn->value() == 1);
    btn->label(drone ? "Modo: Continuo (Sopro/Corda)" : "Modo: Percussivo (Bateria)");
    g_audio.isDrone.store(drone);

    int selIdx = get_selected_preset_index();
    {
        std::lock_guard<std::mutex> lock(g_audio.mtx);
        if (selIdx >= 0 && selIdx < (int)g_presets.size()) {
            g_presets[selIdx].isDrone = drone;
            for (auto& v : g_audio.voices) {
                if (v.active && v.presetId == g_presets[selIdx].id) {
                    v.isDrone = drone;
                    if (!drone) v.envStage = 2;
                }
            }
        }
    }

    if (!drone) {
        release_manual_drone();
    } else if (g_audio.isPlaying.load()) {
        spawn_manual_voice(true);
    }
}

void cb_play_stop(Fl_Widget* w, void*) {
    bool playing = !g_audio.isPlaying.load();
    g_audio.isPlaying.store(playing);
    if (playing) {
        w->label("PARAR STREAM");
        w->color(FL_RED);
        spawn_manual_voice(true);
    } else {
        w->label("INICIAR STREAM");
        w->color(FL_GREEN);
        release_manual_drone();
    }
    w->redraw();
}

void cb_trigger(Fl_Widget*, void*) {
    spawn_manual_voice(false);
}

void cb_select_preset(Fl_Widget*, void*) {
    int line = browserPresets->value();
    if (line < 1 || line > (int)g_presets.size()) return;
    apply_preset(line - 1);
}

void cb_save_preset(Fl_Widget*, void*) {
    std::string name = inputPresetName->value();
    if (name.empty()) {
        fl_alert("Insira um nome para o preset.");
        return;
    }

    int selIdx = get_selected_preset_index();
    std::string newId;
    if (selIdx >= 0 && selIdx < (int)g_presets.size() && name == g_presets[selIdx].name) {
        newId = next_variant_id(g_presets[selIdx].id);
        name = g_presets[selIdx].name + " (" + newId + ")";
    } else {
        newId = next_integer_id();
    }

    SynthPreset p{
        newId, name,
        sliderFreqL->value(), sliderFreqR->value(),
        sliderAmpL->value(), sliderAmpR->value(),
        sliderHarm2->value(), sliderHarm3->value(), sliderNoise->value(),
        sliderAttack->value(), sliderDecay->value(), sliderSustain->value(),
        sliderPitchDrop->value(), btnDroneMode->value() == 1
    };

    int insertPos = (selIdx >= 0 && selIdx < (int)g_presets.size()) ? selIdx + 1 : (int)g_presets.size();
    {
        std::lock_guard<std::mutex> lock(g_audio.mtx);
        g_presets.insert(g_presets.begin() + insertPos, p);
    }

    save_presets_to_disk();
    refresh_preset_browser(insertPos);
    apply_preset(insertPos);
    fl_message("Preset gravado como p%s!", newId.c_str());
}

void cb_export_mp3(Fl_Widget* w, void*) {
    std::string seqText = inputSequence->value() ? inputSequence->value() : "";
    save_sequence_to_disk(seqText);

    Fl_Native_File_Chooser chooser(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.title("Exportar MP3 Alta Qualidade (320 kbps)");
    chooser.filter("MP3 Audio\t*.mp3");
    chooser.preset_file("sequencia.mp3");

    if (chooser.show() != 0) return;

    std::string chosen = chooser.filename() ? chooser.filename() : "";
    if (chosen.empty()) return;
    std::string outPath = ensure_extension(chosen, ".mp3");

    w->deactivate();
    Fl::check();

    std::string errMsg;
    bool ok = render_and_encode_mp3_320k(seqText, outPath, errMsg);

    w->activate();
    if (!ok) {
        fl_alert("%s", errMsg.c_str());
        return;
    }

    fl_message("MP3 (320 kbps) exportado com sucesso para:\n%s", outPath.c_str());
}

void cb_export_youtube(Fl_Widget* w, void*) {
    std::string seqText = inputSequence->value() ? inputSequence->value() : "";
    save_sequence_to_disk(seqText);

    Fl_Native_File_Chooser chooser(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.title("Exportar Video Compativel YouTube (MP4 720p30 + AAC 320k)");
    chooser.filter("MP4 Video\t*.mp4");
    chooser.preset_file("youtube_fractal.mp4");

    if (chooser.show() != 0) return;

    std::string chosen = chooser.filename() ? chooser.filename() : "";
    if (chosen.empty()) return;
    std::string outPath = ensure_extension(chosen, ".mp4");

    w->deactivate();
    Fl::check();

    std::string errMsg;
    bool ok = render_and_encode_youtube_mp4(seqText, outPath, errMsg);

    w->activate();
    if (!ok) {
        fl_alert("%s", errMsg.c_str());
        return;
    }

    fl_message("Video compativel com o YouTube exportado para:\n%s", outPath.c_str());
}

void cb_run_seq(Fl_Widget* w, void*) {
    std::string seqText = inputSequence->value() ? inputSequence->value() : "";
    save_sequence_to_disk(seqText);

    if (g_seqUiActive.load()) {
        {
            std::lock_guard<std::mutex> lock(g_audio.mtx);
            g_audio.seqActive = false;
            for (auto& ev : g_audio.seqEvents) {
                if (ev.droneVoiceIdx >= 0 && ev.droneVoiceIdx < (int)g_audio.voices.size()) {
                    ActiveVoice& v = g_audio.voices[ev.droneVoiceIdx];
                    v.releasing = true;
                    v.isDrone = false;
                    v.envStage = 2;
                }
                ev.droneVoiceIdx = -1;
                ev.finished = true;
            }
        }
        g_seqUiActive.store(false);
        Fl::remove_timeout(seq_ui_poll_cb);
        w->label("Executar Sequencia");
        w->color(FL_BACKGROUND_COLOR);
        w->redraw();
        return;
    }

    if (!g_audio.alsaOk.load()) {
        fl_alert("ALSA nao inicializou. Verifica o terminal para o erro snd_pcm.");
        return;
    }

    std::string err;
    std::vector<ScheduledEvent> parsed;
    if (!parse_sequence_text(seqText, parsed, err)) {
        fl_alert("%s", err.c_str());
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_audio.mtx);
        g_audio.seqEvents = std::move(parsed);
        g_audio.seqElapsed = 0.0;
        g_audio.seqActive = true;
    }

    g_seqUiActive.store(true);
    w->label("Parar Sequencia");
    w->color(FL_YELLOW);
    w->redraw();
    Fl::add_timeout(0.033, seq_ui_poll_cb);
}

Fl_Value_Slider* create_slider(int x, int y, int w, int h, const char* label, double minV, double maxV, double stepV, int paramId) {
    Fl_Value_Slider* s = new Fl_Value_Slider(x, y, w, h, label);
    s->type(FL_HOR_NICE_SLIDER);
    s->align(FL_ALIGN_LEFT);
    s->bounds(minV, maxV);
    s->step(stepV);
    s->callback(cb_slider, (void*)(intptr_t)paramId);
    return s;
}

int main(int argc, char** argv) {
    std::srand(42);
    load_presets_from_disk();
    std::string initialSeq = load_sequence_from_disk();

    std::thread audioThread(audio_thread_func);

    Fl_Window* win = new Fl_Window(1080, 665, "Sintetizador Stereo FLTK + ALSA");
    win->begin();

    Fl_Box* boxList = new Fl_Box(15, 10, 210, 22, "PRESETS (ID -> p[id])");
    boxList->labelfont(FL_BOLD);

    browserPresets = new Fl_Hold_Browser(15, 38, 210, 562);
    browserPresets->callback(cb_select_preset);

    Fl_Box* boxTitle = new Fl_Box(240, 10, 580, 22, "EDICAO DE PRESET & CONTROLO EM TEMPO REAL");
    boxTitle->labelfont(FL_BOLD);

    inputPresetName = new Fl_Input(340, 38, 340, 26, "Nome Preset:");
    Fl_Button* btnSave = new Fl_Button(690, 38, 130, 26, "Gravar Preset");
    btnSave->callback(cb_save_preset);

    btnResetPreset = new Fl_Button(690, 70, 130, 26, "Reset Preset");
    btnResetPreset->callback(cb_reset_preset);

    Fl_Box* boxStereo = new Fl_Box(240, 104, 580, 22, "CONTROLO ESTEREO (Frequencia & Amplitude)");
    boxStereo->labelfont(FL_BOLD);

    sliderFreqL = create_slider(365, 130, 455, 22, "Freq. Esquerda (Hz):", 10.0, 2000.0, 0.5, PARAM_FREQ_L);
    sliderFreqR = create_slider(365, 156, 455, 22, "Freq. Direita (Hz):", 10.0, 2000.0, 0.5, PARAM_FREQ_R);
    sliderAmpL  = create_slider(365, 182, 455, 22, "Amp. Esquerda:", 0.0, 1.0, 0.01, PARAM_AMP_L);
    sliderAmpR  = create_slider(365, 208, 455, 22, "Amp. Direita:", 0.0, 1.0, 0.01, PARAM_AMP_R);

    Fl_Box* boxTimbre = new Fl_Box(240, 238, 580, 22, "TIMBRE, HARMONICOS & ENVELOPE (ADSR)");
    boxTimbre->labelfont(FL_BOLD);

    sliderHarm2     = create_slider(365, 264, 455, 20, "2o Harmonico:", 0.0, 1.0, 0.01, PARAM_HARM2);
    sliderHarm3     = create_slider(365, 288, 455, 20, "3o Harmonico:", 0.0, 1.0, 0.01, PARAM_HARM3);
    sliderNoise     = create_slider(365, 312, 455, 20, "Ruido (Sopro/Caixa):", 0.0, 1.0, 0.01, PARAM_NOISE);
    sliderAttack    = create_slider(365, 336, 455, 20, "Attack (s):", 0.001, 1.5, 0.005, PARAM_ATTACK);
    sliderDecay     = create_slider(365, 360, 455, 20, "Decay (s):", 0.01, 2.0, 0.01, PARAM_DECAY);
    sliderSustain   = create_slider(365, 384, 455, 20, "Sustain:", 0.0, 1.0, 0.01, PARAM_SUSTAIN);
    sliderPitchDrop = create_slider(365, 408, 455, 20, "Pitch Drop (Kick):", 0.0, 5.0, 0.05, PARAM_PITCH_DROP);

    Fl_Box* boxSeq = new Fl_Box(240, 436, 580, 22, "SEQUENCIA: p9(2 16 0 [G — — (G-A) . F# Bb C' C,])");
    boxSeq->labelfont(FL_BOLD);

    inputSequence = new Fl_Multiline_Input(240, 462, 440, 88);
    inputSequence->value(initialSeq.c_str());

    btnRunSeq = new Fl_Button(690, 462, 130, 40, "Executar Sequencia");
    btnRunSeq->callback(cb_run_seq);

    btnExportMp3 = new Fl_Button(690, 510, 130, 40, "Exportar MP3");
    btnExportMp3->callback(cb_export_mp3);

    btnPlayStop = new Fl_Button(240, 568, 175, 32, "INICIAR STREAM");
    btnPlayStop->color(FL_GREEN);
    btnPlayStop->labelfont(FL_BOLD);
    btnPlayStop->callback(cb_play_stop);

    btnTrigger = new Fl_Button(425, 568, 165, 32, "Tocar / Bater Nota");
    btnTrigger->callback(cb_trigger);

    btnDroneMode = new Fl_Button(600, 568, 220, 32, "Modo: Continuo (Sopro/Corda)");
    btnDroneMode->type(FL_TOGGLE_BUTTON);
    btnDroneMode->callback(cb_drone_toggle);

    Fl_Box* boxVisor = new Fl_Box(835, 10, 230, 22, "VISOR FRACTAL / HARMONICO");
    boxVisor->labelfont(FL_BOLD);

    g_visor = new FractalVisor(835, 38, 230, 230);

    Fl_Box* boxVisInfo = new Fl_Box(835, 276, 230, 64,
        "Sintonizado com Freq L/R,\n"
        "2o/3o Harmonico, Ruido\n"
        "e energia das vozes ativas.");
    boxVisInfo->labelsize(11);
    boxVisInfo->align(FL_ALIGN_INSIDE | FL_ALIGN_LEFT | FL_ALIGN_TOP);

    btnExportYt = new Fl_Button(835, 352, 230, 44, "Exportar Video (YT)");
    btnExportYt->labelfont(FL_BOLD);
    btnExportYt->callback(cb_export_youtube);

    win->end();

    refresh_preset_browser(0);
    apply_preset(0);

    Fl::add_timeout(0.033, visor_idle_poll_cb);

    win->show(argc, argv);
    int ret = Fl::run();

    save_sequence_to_disk(inputSequence->value() ? inputSequence->value() : "");
    g_seqUiActive.store(false);
    Fl::remove_timeout(seq_ui_poll_cb);
    Fl::remove_timeout(visor_idle_poll_cb);
    g_audio.running.store(false);
    if (audioThread.joinable()) audioThread.join();

    return ret;
}
