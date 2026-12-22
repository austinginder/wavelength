#include "effects.hpp"

#include "analyze.hpp"
#include "automation.hpp"
#include "dsp.hpp"
#include "engine.hpp"
#include "loudness.hpp"
#include "midifx.hpp"
#include "sampler.hpp"
#include "audio_file.hpp"

#include <signalsmith-linear/fft.h>
#include <signalsmith-stretch/signalsmith-stretch.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <map>
#include <set>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace wl {

namespace {

using dsp::Biquad;
using dsp::dbToLin;

// mix: 0 = dry only, 1 = wet only
inline float blend(float dry, double wet, double mix) { return (float)(dry * (1.0 - mix) + wet * mix); }

void checkKeys(const json &j, std::initializer_list<const char *> allowed, Effect &fx) {
    for (auto &[k, _] : j.items()) {
        if (k == "type" || k == "automate" || k == "lfo" || k == "bypass" || k == "match" || k == "matchMs" || k == "intended") continue;
        bool ok = false;
        for (auto *a : allowed) ok |= k == a;
        if (!ok) fx.warnings.push_back(fx.label + ": unknown setting '" + k + "' ignored");
    }
}

// ---------------------------------------------------------------------------------- gain
struct Gain : Effect {
    Envelope db;
    Gain(const json &j, const Job &job) { label = "gain"; db = param(j, "db", 0, job.tempo); checkKeys(j, {"db"}, *this); }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        for (size_t i = 0; i < a.frames(); ++i) {
            const float g = (float)dbToLin(db.at(i / sr));
            a.left[i] *= g; a.right[i] *= g;
        }
        return true;
    }
};

// ------------------------------------------------------------------------------------ eq
// a band's freq, q and gain are automatable: "automate" (and "lfo") on the band itself,
// {"type": "peak", "freq": 1000, "gain": 0, "automate": {"gain": [[0, 0], [16, 6]]}}
struct Eq : Effect {
    struct Band { Biquad::Type type; Envelope freq, q, gain; bool moving = false; };
    std::vector<Band> bands;
    Eq(const json &j, const Job &job, std::string &err) {
        label = "eq";
        static const std::map<std::string, Biquad::Type> types = {
            {"highpass", Biquad::HighPass}, {"lowpass", Biquad::LowPass}, {"bandpass", Biquad::BandPass},
            {"peak", Biquad::Peak}, {"lowshelf", Biquad::LowShelf}, {"highshelf", Biquad::HighShelf}};
        for (auto &b : j.value("bands", json::array())) {
            auto t = types.find(b.value("type", "peak"));
            if (t == types.end()) { err = "eq band type must be one of highpass, lowpass, bandpass, peak, lowshelf, highshelf"; return; }
            Band band{t->second, param(b, "freq", 1000, job.tempo, true), param(b, "q", 0.7071, job.tempo), param(b, "gain", 0, job.tempo)};
            band.moving = !band.freq.constant() || !band.q.constant() || !band.gain.constant();
            if (band.moving) {
                const std::string n = "bands[" + std::to_string(bands.size()) + "].";
                for (auto [k, e] : {std::pair<const char *, const Envelope *>{"freq", &band.freq}, {"q", &band.q}, {"gain", &band.gain}})
                    if (!e->constant()) bandCurves.push_back({n + k, *e});
            }
            bands.push_back(std::move(band));
        }
        checkKeys(j, {"bands"}, *this);
    }
    std::vector<Curve> bandCurves;   // the moving bands' curves, for the report (makeEffect adds them)
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        for (const auto &b : bands) {
            if (!b.moving) {
                for (int ch = 0; ch < 2; ++ch) {
                    Biquad f;
                    f.set(b.type, b.freq.at(0), b.q.at(0), b.gain.at(0), sr);
                    auto &x = ch ? a.right : a.left;
                    for (auto &s : x) s = (float)f.process(s);
                }
                continue;
            }
            Biquad fl, fr;   // new coefficients every 32 samples, the filters' state kept
            for (size_t i = 0; i < a.frames(); ++i) {
                if (i % 32 == 0) {
                    const double t = i / sr;
                    fl.set(b.type, b.freq.at(t), b.q.at(t), b.gain.at(t), sr);
                    fr.b0 = fl.b0; fr.b1 = fl.b1; fr.b2 = fl.b2; fr.a1 = fl.a1; fr.a2 = fl.a2;
                }
                a.left[i] = (float)fl.process(a.left[i]);
                a.right[i] = (float)fr.process(a.right[i]);
            }
        }
        return true;
    }
};

// -------------------------------------------------------------------------------- filter
struct Filter : Effect {
    Biquad::Type type = Biquad::LowPass;
    Envelope cutoff, q, mix;
    Filter(const json &j, const Job &job, std::string &err) {
        label = "filter";
        const std::string mode = j.value("mode", "lowpass");
        if (mode == "lowpass") type = Biquad::LowPass;
        else if (mode == "highpass") type = Biquad::HighPass;
        else if (mode == "bandpass") type = Biquad::BandPass;
        else { err = "filter mode must be lowpass, highpass or bandpass"; return; }
        cutoff = param(j, "cutoff", 1000, job.tempo, true);
        q = param(j, "resonance", 0.7071, job.tempo);
        mix = param(j, "mix", 1, job.tempo);
        checkKeys(j, {"mode", "cutoff", "resonance", "mix"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        Biquad fl, fr;
        for (size_t i = 0; i < a.frames(); ++i) {
            if (i % 32 == 0) {
                const double t = i / sr;
                fl.set(type, cutoff.at(t), q.at(t), 0, sr);
                fr.b0 = fl.b0; fr.b1 = fl.b1; fr.b2 = fl.b2; fr.a1 = fl.a1; fr.a2 = fl.a2;
            }
            const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
            a.left[i] = blend(a.left[i], fl.process(a.left[i]), m);
            a.right[i] = blend(a.right[i], fr.process(a.right[i]), m);
        }
        return true;
    }
};

// --------------------------------------------------------------------------------- delay
// A delay time in samples along the timeline. A time in beats follows the tempo map: the echo heard at song time t is
// the input from that many song beats before t, so echoes stay on the beat through a tempo change (the read head
// moves, as a tempo-synced delay plugin's does). One tempo, or a time in ms: a constant.
struct DelaySpan {
    double fixed = 1, longest = 1;
    std::vector<double> grid;   // with a tempo map: the time at every 64th sample, read between
    double at(size_t i) const {
        if (grid.empty()) return fixed;
        const size_t k = std::min(i / 64, grid.size() - 2);
        return grid[k] + (grid[k + 1] - grid[k]) * (double)(i - k * 64) / 64;
    }
};
DelaySpan delaySpan(double beats, double ms, const Job &job, size_t frames) {
    const double sr = job.sampleRate;
    const TempoMap &tm = job.tempo;
    DelaySpan s;
    if (ms > 0 || tm.points().size() < 2) {
        s.fixed = s.longest = std::max(1.0, (ms > 0 ? ms / 1000.0 : beats * 60.0 / tm.bpmAtBeat(0)) * sr);
        return s;
    }
    s.grid.resize(frames / 64 + 2);
    for (size_t k = 0; k < s.grid.size(); ++k) {
        const double t = (double)(k * 64) / sr, b = tm.secToBeat(t);
        const double sec = b >= beats ? t - tm.beatToSec(b - beats) : beats * 60.0 / tm.bpmAtBeat(0);   // before the song: its first tempo
        s.grid[k] = std::max(1.0, sec * sr);
        s.longest = std::max(s.longest, s.grid[k]);
    }
    return s;
}

struct Delay : Effect {
    double timeBeats, timeMs, feedback, hp, lp;
    bool pingpong, filterEchoes;   // filterEchoes: every echo passes the filters, the first included (Logic's Tape Delay)
    Envelope mix;
    std::vector<std::unique_ptr<Effect>> loop;   // "loopFx": effects inside the feedback loop
    // "right": the right side's own time and feedback, "crossfeed": each side's echo into the other's line
    bool sides = false;
    double timeBeatsR = 0, timeMsR = 0, feedbackR = 0, crossLR = 0, crossRL = 0;
    // "taps": echoes of the input's mono sum, each at its time, level, pan and filters; one of them feeds back
    struct Tap { double beats = 0, ms = 0, gain = 1, pan = 0, hp = 0, lp = 0; };
    std::vector<Tap> taps;
    int feedbackTap = 0;
    // tape wow (a periodic sweep of the delay time) and flutter (a random step to a new time at its rate, glided)
    double wowRate = 0, wowDepthMs = 0, flutterRate = 0, flutterDepthMs = 0;
    bool wowTriangle = false;
    Delay(const json &j, const Job &job, std::string &err) {
        label = "delay";
        timeBeats = j.value("time", 0.75);
        timeMs = j.value("ms", 0.0);
        feedback = std::clamp(j.value("feedback", 0.35), 0.0, 0.97);
        hp = j.value("highpass", 250.0);
        lp = j.value("lowpass", 5000.0);
        pingpong = j.value("pingpong", true);
        filterEchoes = j.value("filterEchoes", false);
        mix = param(j, "mix", 0.25, job.tempo);
        if (j.contains("right")) {
            const json &r = j["right"];
            if (!r.is_object()) { err = "delay: \"right\" is {\"time\": 0.5, \"feedback\": 0.3} (the right side's own time and feedback)"; return; }
            for (auto &[k, v] : r.items())
                if (k != "time" && k != "ms" && k != "feedback") warnings.push_back("delay: unknown key 'right." + k + "' ignored");
            sides = true;
            timeBeatsR = r.value("time", r.contains("ms") ? 0.0 : timeBeats);
            timeMsR = r.value("ms", r.contains("time") ? 0.0 : timeMs);
            feedbackR = std::clamp(r.value("feedback", feedback), 0.0, 0.97);
        }
        if (j.contains("crossfeed")) {
            const json &x = j["crossfeed"];
            if (x.is_number()) crossLR = crossRL = x.get<double>();
            else if (x.is_array() && x.size() == 2 && x[0].is_number() && x[1].is_number()) { crossLR = x[0].get<double>(); crossRL = x[1].get<double>(); }
            else { err = "delay: \"crossfeed\" is a number or [left to right, right to left], 0-1"; return; }
            crossLR = std::clamp(crossLR, 0.0, 0.97); crossRL = std::clamp(crossRL, 0.0, 0.97);
            sides = true;
            if (!j.contains("right")) { timeBeatsR = timeBeats; timeMsR = timeMs; feedbackR = feedback; }
        }
        if (j.contains("taps")) {
            const json &t = j["taps"];
            if (!t.is_array() || t.empty() || t.size() > 32) { err = "delay: \"taps\" is a list of 1 to 32 taps, each {\"time\": 0.5, \"level\": -6, \"pan\": -0.5}"; return; }
            for (size_t i = 0; i < t.size(); ++i) {
                const json &x = t[i];
                if (!x.is_object() || !(x.contains("time") || x.contains("ms"))) { err = "delay: taps[" + std::to_string(i) + "] needs a \"time\" (beats) or \"ms\""; return; }
                for (auto &[k, v] : x.items())
                    if (k != "time" && k != "ms" && k != "level" && k != "pan" && k != "highpass" && k != "lowpass")
                        warnings.push_back("delay: unknown key 'taps[" + std::to_string(i) + "]." + k + "' ignored");
                Tap tp;
                tp.beats = x.value("time", 0.0);
                tp.ms = x.value("ms", 0.0);
                tp.gain = std::pow(10.0, std::clamp(x.value("level", 0.0), -120.0, 24.0) / 20);
                tp.pan = std::clamp(x.value("pan", 0.0), -1.0, 1.0);
                tp.hp = x.value("highpass", 0.0);
                tp.lp = x.value("lowpass", 0.0);
                taps.push_back(tp);
            }
            feedbackTap = j.value("feedbackTap", 0);
            if (feedbackTap < 0 || feedbackTap >= (int)taps.size()) { err = "delay: \"feedbackTap\" is the index (from 0) of the tap that feeds back"; return; }
            if (sides) { err = "delay: \"taps\" doesn't combine with \"right\" or \"crossfeed\""; return; }
            if (j.contains("time") || j.contains("ms") || j.contains("pingpong"))
                warnings.push_back("delay: with \"taps\", each tap has its own time and pan; \"time\", \"ms\" and \"pingpong\" are ignored");
        } else if (j.contains("feedbackTap")) warnings.push_back("delay: \"feedbackTap\" only applies with \"taps\"; ignored");
        for (const char *k : {"wow", "flutter"}) {
            if (!j.contains(k)) continue;
            const json &m = j[k];
            if (!m.is_object() || !m.contains("rate") || !m.contains("depth") || !m["rate"].is_number() || !m["depth"].is_number()) {
                err = std::string("delay: \"") + k + "\" is {\"rate\": Hz, \"depth\": ms}"; return;
            }
            for (auto &[mk, mv] : m.items())
                if (mk != "rate" && mk != "depth" && !(std::string(k) == "wow" && mk == "shape")) warnings.push_back(std::string("delay: unknown key '") + k + "." + mk + "' ignored");
            const double rate = std::clamp(m["rate"].get<double>(), 0.01, 50.0), depth = std::clamp(m["depth"].get<double>(), 0.0, 50.0);
            if (std::string(k) == "wow") {
                wowRate = rate; wowDepthMs = depth;
                const std::string shape = m.value("shape", "sine");
                if (shape != "sine" && shape != "triangle") { err = "delay: wow.shape is \"sine\" or \"triangle\""; return; }
                wowTriangle = shape == "triangle";
            } else { flutterRate = rate; flutterDepthMs = depth; }
        }
        if ((wowDepthMs > 0 || flutterDepthMs > 0) && (!taps.empty() || j.contains("loopFx"))) {
            err = "delay: \"wow\" and \"flutter\" don't combine with \"taps\" or \"loopFx\" yet"; return;
        }
        if ((sides || !taps.empty()) && j.contains("loopFx")) { err = "delay: \"loopFx\" doesn't combine with \"right\", \"crossfeed\" or \"taps\" yet"; return; }
        if (sides && pingpong && j.contains("pingpong")) warnings.push_back("delay: \"pingpong\" is ignored with \"right\" or \"crossfeed\" (set the crossfeed instead)");
        if (sides) pingpong = false;
        if (j.contains("loopFx")) {
            if (!j["loopFx"].is_array()) { err = "delay: \"loopFx\" must be an array of effects"; return; }
            for (size_t i = 0; i < j["loopFx"].size(); ++i) {
                const json &e = j["loopFx"][i];
                if (e.is_object() && e.value("bypass", false)) continue;
                auto fx = makeEffect(e, job, "loopFx[" + std::to_string(i) + "]", err);
                if (!fx) return;
                for (auto &w : fx->warnings) warnings.push_back("delay loopFx: " + w);
                fx->warnings.clear();
                loop.push_back(std::move(fx));
            }
        }
        checkKeys(j, {"time", "ms", "feedback", "highpass", "lowpass", "pingpong", "mix", "loopFx", "filterEchoes", "right", "crossfeed", "taps", "feedbackTap",
                      "wow", "flutter"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &err) override {
        const double sr = c.job.sampleRate;
        if (!taps.empty()) return processTaps(a, c);
        const DelaySpan d = delaySpan(timeBeats, timeMs, c.job, a.frames());
        if (!loop.empty()) return processLoop(a, c, d, err);
        const DelaySpan dR = sides ? delaySpan(timeBeatsR, timeMsR, c.job, a.frames()) : d;
        const double fbGainR = sides ? feedbackR : feedback;
        // wow and flutter move both sides' delay time together (one tape): a sine or triangle sweep of +-wow depth,
        // and a new random offset within +-flutter depth at each flutter tick, glided over about 12 ms
        const double mod = (wowDepthMs + flutterDepthMs) * 0.001 * sr;
        dsp::DelayLine L, R;
        L.resize((size_t)(d.longest + mod) + 4); R.resize((size_t)(dR.longest + mod) + 4);
        Biquad hpl, hpr, lpl, lpr;
        hpl.set(Biquad::HighPass, hp, 0.7071, 0, sr); hpr = hpl;
        lpl.set(Biquad::LowPass, lp, 0.7071, 0, sr); lpr = lpl;
        uint32_t seed = 0x9e3779b9u;
        double flutterTarget = 0, flutterNow = 0, flutterPhase = 1;
        const double glide = 1 - std::exp(-1 / (0.012 * sr));
        for (size_t i = 0; i < a.frames(); ++i) {
            double off = 0;
            if (wowDepthMs > 0) {
                const double ph = std::fmod(i * wowRate / sr, 1.0);
                off += wowDepthMs * (wowTriangle ? 1 - 4 * std::fabs(ph - 0.5) : std::sin(2 * dsp::kPi * ph));
            }
            if (flutterDepthMs > 0) {
                flutterPhase += flutterRate / sr;
                if (flutterPhase >= 1) {
                    flutterPhase -= 1;
                    seed = seed * 1664525u + 1013904223u;
                    flutterTarget = flutterDepthMs * ((seed >> 8) * (2.0 / 16777216.0) - 1);
                }
                flutterNow += (flutterTarget - flutterNow) * glide;
                off += flutterNow;
            }
            const double offS = off * 0.001 * sr;   // around the set time (the line keeps room for the swing)
            double tl = L.tap(std::max(1.0, d.at(i) + offS)), tr = R.tap(std::max(1.0, dR.at(i) + offS));
            const double ftl = lpl.process(hpl.process(tl)), ftr = lpr.process(hpr.process(tr));
            const double fbl = ftl * feedback, fbr = ftr * fbGainR;
            if (filterEchoes) tl = ftl, tr = ftr;
            const double inL = a.left[i], inR = a.right[i];
            if (pingpong) { L.push((inL + inR) * 0.5 + fbr); R.push(fbl); }
            else { L.push(inL + fbl + ftr * crossRL); R.push(inR + fbr + ftl * crossLR); }
            const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
            a.left[i] = blend(a.left[i], tl, m);
            a.right[i] = blend(a.right[i], tr, m);
        }
        return true;
    }
    // taps: one line of the input's mono sum; each tap reads it at its time through its own filters, at its level and
    // pan (the near side at full level, the far side falling as (1 - |pan|)^2); the feedback tap's echo goes back in
    bool processTaps(Audio &a, const FxContext &c) {
        const double sr = c.job.sampleRate;
        struct Live { DelaySpan d; double gl, gr; Biquad h, l; bool hp, lp; };
        std::vector<Live> live;
        double longest = 1;
        for (auto &t : taps) {
            Live x;
            x.d = delaySpan(t.beats, t.ms, c.job, a.frames());
            x.gl = t.gain * (t.pan > 0 ? (1 - t.pan) * (1 - t.pan) : 1.0);
            x.gr = t.gain * (t.pan < 0 ? (1 + t.pan) * (1 + t.pan) : 1.0);
            x.hp = t.hp > 0; x.lp = t.lp > 0 && t.lp < 0.49 * sr;
            if (x.hp) x.h.set(Biquad::HighPass, t.hp, 0.7071, 0, sr);
            if (x.lp) x.l.set(Biquad::LowPass, t.lp, 0.7071, 0, sr);
            longest = std::max(longest, x.d.longest);
            live.push_back(std::move(x));
        }
        dsp::DelayLine line;
        line.resize((size_t)longest + 4);
        for (size_t i = 0; i < a.frames(); ++i) {
            double wl = 0, wr = 0, back = 0;
            for (size_t k = 0; k < live.size(); ++k) {
                Live &x = live[k];
                double v = line.tap(x.d.at(i));
                if (x.hp) v = x.h.process(v);
                if (x.lp) v = x.l.process(v);
                if ((int)k == feedbackTap) back = v;
                wl += v * x.gl; wr += v * x.gr;
            }
            line.push((a.left[i] + a.right[i]) * 0.5 + back * feedback);
            const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
            a.left[i] = blend(a.left[i], wl, m);
            a.right[i] = blend(a.right[i], wr, m);
        }
        return true;
    }
    // With effects in the loop the echoes are rendered one generation at a time over the whole timeline:
    // echo 1 = the input delayed; echo k+1 = echo k through loopFx, the loop filters and the feedback
    // gain, delayed again (channels swapped for ping-pong). For linear effects (filters, frequency and
    // pitch shifters, EQ) this is exactly a feedback loop; distortion in the loop shapes each echo on its own.
    bool processLoop(Audio &a, const FxContext &c, const DelaySpan &d, std::string &err) {
        const double sr = c.job.sampleRate;
        const size_t n = a.frames();
        auto delayed = [&](Audio &x) {
            for (auto *ch : {&x.left, &x.right}) {
                dsp::DelayLine line;
                line.resize((size_t)d.longest + 4);
                for (size_t i = 0; i < n; ++i) { const double t = line.tap(d.at(i)); line.push((*ch)[i]); (*ch)[i] = (float)t; }
            }
        };
        auto peak = [&](const Audio &x) {
            float p = 0;
            for (size_t i = 0; i < n; ++i) p = std::max({p, std::fabs(x.left[i]), std::fabs(x.right[i])});
            return (double)p;
        };
        Audio gen = a, wet;
        if (pingpong)
            for (size_t i = 0; i < n; ++i) { gen.left[i] = (a.left[i] + a.right[i]) * 0.5f; gen.right[i] = 0; }
        delayed(gen);
        if (filterEchoes)   // the first echo through the filters too
            for (auto *ch : {&gen.left, &gen.right}) {
                Biquad h, l;
                h.set(Biquad::HighPass, hp, 0.7071, 0, sr);
                l.set(Biquad::LowPass, lp, 0.7071, 0, sr);
                for (auto &v : *ch) v = (float)l.process(h.process(v));
            }
        wet = gen;
        const double inPeak = std::max(peak(gen), 1e-9);
        const int maxGen = 256;
        int g = 1;
        for (; g < maxGen; ++g) {
            for (auto &fx : loop) {
                if (!fx->process(gen, c, err)) { err = "delay loopFx " + fx->label + ": " + err; return false; }
                for (auto &w : fx->warnings)
                    if (std::find(warnings.begin(), warnings.end(), "delay loopFx: " + w) == warnings.end()) warnings.push_back("delay loopFx: " + w);
                fx->warnings.clear();
            }
            for (auto *ch : {&gen.left, &gen.right}) {
                Biquad h, l;
                h.set(Biquad::HighPass, hp, 0.7071, 0, sr);
                l.set(Biquad::LowPass, lp, 0.7071, 0, sr);
                for (auto &v : *ch) v = (float)(l.process(h.process(v)) * feedback);
            }
            if (pingpong) std::swap(gen.left, gen.right);
            delayed(gen);
            const double p = peak(gen);
            if (!std::isfinite(p) || p > inPeak * 16) {
                warnings.push_back("delay: the loopFx feedback runs away (echo " + std::to_string(g + 1) +
                                   " is 24 dB over the first); stopped there. Lower \"feedback\" or the gain in loopFx");
                break;
            }
            if (p < inPeak * 1e-4) break;   // 80 dB down: inaudible
            for (size_t i = 0; i < n; ++i) { wet.left[i] += gen.left[i]; wet.right[i] += gen.right[i]; }
        }
        if (g == maxGen) warnings.push_back("delay: loopFx echoes still sounding after 256 repeats were cut off");
        for (size_t i = 0; i < n; ++i) {
            const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
            a.left[i] = blend(a.left[i], wet.left[i], m);
            a.right[i] = blend(a.right[i], wet.right[i], m);
        }
        return true;
    }
};

// -------------------------------------------------------------------------------- reverb
// 8-line feedback delay network: input diffusion, slowly modulated lines, per-line damping,
// Hadamard mixing, T60-accurate decay.
struct Reverb : Effect {
    double size, predelayMs, damping, width, hp;
    Envelope mix, decay, freeze;
    Reverb(const json &j, const Job &job) {
        label = "reverb";
        decay = param(j, "decay", 2.5, job.tempo);
        freeze = param(j, "freeze", 0, job.tempo);
        size = std::clamp(j.value("size", 0.7), 0.0, 1.0);
        predelayMs = std::max(0.0, j.value("predelay", 15.0));
        damping = std::clamp(j.value("damping", 0.5), 0.0, 1.0);
        width = std::clamp(j.value("width", 1.0), 0.0, 1.5);
        hp = j.value("highpass", 150.0);
        mix = param(j, "mix", 0.3, job.tempo);
        checkKeys(j, {"decay", "freeze", "size", "predelay", "damping", "width", "highpass", "mix"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        static const double baseMs[8] = {29.7, 37.1, 41.1, 43.7, 53.3, 59.9, 67.7, 73.1};
        static const double diffMs[4] = {4.7, 3.6, 12.7, 9.3};
        const double scale = 0.45 + size * 1.1;
        dsp::DelayLine lines[8], diff[4], pre;
        double len[8], gain[8];
        dsp::OnePoleLP damp[8];
        auto setGains = [&](double rt60) {
            for (int k = 0; k < 8; ++k) gain[k] = std::pow(10.0, -3.0 * (len[k] / sr) / std::max(0.1, rt60));
        };
        for (int k = 0; k < 8; ++k) {
            len[k] = baseMs[k] * scale * sr / 1000.0;
            lines[k].resize((size_t)(len[k] + 64));
            damp[k].set(18000.0 * (1.0 - damping) + 1500.0 * damping, sr);
        }
        setGains(decay.at(0));
        const bool decayMoves = !decay.constant(), freezes = !(freeze.constant() && freeze.at(0) <= 0);
        // freeze: 0..1, smoothed over ~20 ms; 1 = lossless loop (no decay, no damping), input muted
        const double fzCoef = std::exp(-1.0 / (0.02 * sr));
        double fz = std::clamp(freeze.at(0), 0.0, 1.0);
        for (int k = 0; k < 4; ++k) diff[k].resize((size_t)(diffMs[k] * sr / 1000.0) + 4);
        const double preLen = std::max(1.0, predelayMs * sr / 1000.0);
        pre.resize((size_t)preLen + 4);
        Biquad inHp;
        inHp.set(Biquad::HighPass, hp, 0.7071, 0, sr);
        double phase = 0;
        const double lfoInc = 2 * dsp::kPi * 0.35 / sr, modDepth = 0.0012 * sr;
        for (size_t i = 0; i < a.frames(); ++i) {
            if (decayMoves && i % 32 == 0) setGains(decay.at(i / sr));
            if (freezes) {
                const double target = std::clamp(freeze.at(i / sr), 0.0, 1.0);
                fz = target + (fz - target) * fzCoef;
                if (std::fabs(fz - target) < 1e-4) fz = target;   // land exactly: frozen = integer, unmodulated delays
            }
            // input: mono, high-passed, pre-delayed, diffused by four allpasses
            pre.push(inHp.process((a.left[i] + a.right[i]) * 0.5) * (1.0 - fz));
            double x = pre.tap(preLen);
            for (int k = 0; k < 4; ++k) {
                const double dl = diffMs[k] * sr / 1000.0, delayed = diff[k].tap(dl);
                const double v = x + 0.62 * delayed;
                diff[k].push(v);
                x = delayed - 0.62 * v;
            }
            // read the lines (two are gently modulated to avoid metallic ringing)
            phase += lfoInc;
            double y[8];
            for (int k = 0; k < 8; ++k) {
                // frozen, the lines run unmodulated at whole-sample lengths: no interpolation loss, so the
                // sound holds instead of fading
                double d = fz > 0 ? len[k] + (std::round(len[k]) - len[k]) * fz : len[k];
                if (k == 1) d += modDepth * std::sin(phase) * (1.0 - fz);
                if (k == 6) d += modDepth * std::sin(phase * 1.37 + 1.0) * (1.0 - fz);
                const double raw = lines[k].tap(d);
                y[k] = fz > 0 ? (damp[k].process(raw) * gain[k]) * (1.0 - fz) + raw * fz : damp[k].process(raw) * gain[k];
            }
            // Hadamard 8x8 (fast Walsh–Hadamard), normalised
            double h[8];
            for (int k = 0; k < 8; ++k) h[k] = y[k];
            for (int step = 1; step < 8; step <<= 1)
                for (int s = 0; s < 8; s += step << 1)
                    for (int k = s; k < s + step; ++k) { const double u = h[k], v = h[k + step]; h[k] = u + v; h[k + step] = u - v; }
            for (int k = 0; k < 8; ++k) lines[k].push(h[k] * 0.35355339 + x * ((k & 1) ? -0.5 : 0.5));
            double wl = (y[0] - y[2] + y[4] - y[6]) * 0.5, wr = (y[1] - y[3] + y[5] - y[7]) * 0.5;
            const double mid = (wl + wr) * 0.5, side = (wl - wr) * 0.5 * width;
            wl = mid + side; wr = mid - side;
            const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
            a.left[i] = blend(a.left[i], wl, m);
            a.right[i] = blend(a.right[i], wr, m);
        }
        return true;
    }
};

// ------------------------------------------------------------------------------ convolve
// A real room, plate or hall: the input convolved with an impulse response (Logic's and GarageBand's Space
// Designer rooms by name, or any audio file), FFT overlap-add over the whole track. Each IR channel is
// scaled to unit energy, so white noise comes out at its own level and "mix" sits like the reverb's.
struct Convolve : Effect {
    std::string path;
    double predelayMs, lengthSec, hp, lp, width, gainDb;
    Envelope mix;
    Convolve(const json &j, const Job &job, std::string &err) {
        label = "convolve";
        if (!j.contains("ir") || !j["ir"].is_string()) { err = "convolve needs \"ir\": an impulse response (a name from `wavelength samples --search` or a file)"; return; }
        path = findImpulseResponse(j["ir"].get<std::string>(), job.baseDir, err);
        if (path.empty()) return;
        predelayMs = std::clamp(j.value("predelay", 0.0), 0.0, 500.0);
        lengthSec = std::max(0.0, j.value("length", 0.0));
        hp = j.value("highpass", 150.0);
        lp = j.value("lowpass", 0.0);
        width = std::clamp(j.value("width", 1.0), 0.0, 1.5);
        gainDb = j.value("gain", 0.0);
        mix = param(j, "mix", 0.3, job.tempo);
        checkKeys(j, {"ir", "predelay", "length", "highpass", "lowpass", "width", "gain", "mix"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &err) override {
        const double sr = c.job.sampleRate;
        Audio ir;
        int irRate = 0;
        if (!readAudio(path, ir, irRate, err)) return false;
        // to the job's rate (linear interpolation: the IR is noise-like), trimmed with a fade, pre-delayed
        if (irRate != (int)sr && irRate > 0) {
            const double ratio = (double)irRate / sr;
            const size_t n = (size_t)((double)ir.frames() / ratio);
            Audio r;
            r.resize(n);
            for (size_t i = 0; i < n; ++i) {
                const double pos = (double)i * ratio;
                const size_t i0 = std::min((size_t)pos, ir.frames() - 1), i1 = std::min(i0 + 1, ir.frames() - 1);
                const double f = pos - (double)i0;
                r.left[i] = (float)(ir.left[i0] * (1 - f) + ir.left[i1] * f);
                r.right[i] = (float)(ir.right[i0] * (1 - f) + ir.right[i1] * f);
            }
            ir = std::move(r);
        }
        if (lengthSec > 0 && (size_t)(lengthSec * sr) < ir.frames()) {
            const size_t n = (size_t)(lengthSec * sr), fade = std::max<size_t>(1, n / 5);
            ir.left.resize(n); ir.right.resize(n);
            for (size_t i = 0; i < fade; ++i) { const float g = (float)i / (float)fade; ir.left[n - 1 - i] *= g; ir.right[n - 1 - i] *= g; }
        }
        const size_t pre = (size_t)std::lround(predelayMs * 0.001 * sr);
        const size_t L = ir.frames() + pre;
        if (ir.frames() == 0) { err = "convolve: the impulse response is empty"; return false; }
        size_t N = 1024;
        while (N < 2 * L) N <<= 1;
        const size_t B = N - L + 1, bins = N / 2;
        signalsmith::linear::RealFFT<float> fft;
        fft.resize(N);
        const double g = dbToLin(gainDb);
        std::vector<std::complex<float>> H[2];
        for (int ch = 0; ch < 2; ++ch) {
            const std::vector<float> &h = ch ? ir.right : ir.left;
            double energy = 0;
            for (float v : h) energy += (double)v * v;
            const double scale = energy > 0 ? g / std::sqrt(energy) / (double)N : 0;   // unit energy, and the inverse FFT's 1/N
            std::vector<float> t(N, 0.f);
            for (size_t i = 0; i < h.size(); ++i) t[pre + i] = (float)(h[i] * scale);
            H[ch].resize(bins);
            fft.fft(t.data(), H[ch].data());
        }
        const size_t frames = a.frames();
        std::vector<float> wet[2] = {std::vector<float>(frames + N, 0.f), std::vector<float>(frames + N, 0.f)};
        std::vector<float> t(N), y(N);
        std::vector<std::complex<float>> X(bins);
        for (int ch = 0; ch < 2; ++ch) {
            const std::vector<float> &x = ch ? a.right : a.left;
            for (size_t s = 0; s < frames; s += B) {
                const size_t n = std::min(B, frames - s);
                std::fill(t.begin(), t.end(), 0.f);
                std::copy(x.begin() + (long)s, x.begin() + (long)(s + n), t.begin());
                fft.fft(t.data(), X.data());
                X[0] = {X[0].real() * H[ch][0].real(), X[0].imag() * H[ch][0].imag()};   // DC and Nyquist, packed
                for (size_t k = 1; k < bins; ++k) X[k] *= H[ch][k];
                fft.ifft(X.data(), y.data());
                for (size_t i = 0; i < N; ++i) wet[ch][s + i] += y[i];
            }
        }
        Biquad hpL, hpR, lpL, lpR;
        if (hp > 0) { hpL.set(Biquad::HighPass, hp, 0.7071, 0, sr); hpR = hpL; }
        if (lp > 0) { lpL.set(Biquad::LowPass, lp, 0.7071, 0, sr); lpR = lpL; }
        for (size_t i = 0; i < frames; ++i) {
            double wl = wet[0][i], wr = wet[1][i];
            if (hp > 0) { wl = hpL.process(wl); wr = hpR.process(wr); }
            if (lp > 0) { wl = lpL.process(wl); wr = lpR.process(wr); }
            const double mid = (wl + wr) * 0.5, side = (wl - wr) * 0.5 * width;
            const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
            a.left[i] = blend(a.left[i], mid + side, m);
            a.right[i] = blend(a.right[i], mid - side, m);
        }
        return true;
    }
};

// ---------------------------------------------------------------------------- compressor
struct Compressor : Effect {
    double threshold, ratio, attackMs, releaseMs, knee, makeup, mix;
    std::string key;   // "sidechain": detect on another track's audio
    Compressor(const json &j, const Job &) {
        label = "compressor";
        threshold = j.value("threshold", -18.0);
        ratio = std::max(1.0, j.value("ratio", 3.0));
        attackMs = std::max(0.05, j.value("attack", 10.0));
        releaseMs = std::max(1.0, j.value("release", 150.0));
        knee = std::max(0.0, j.value("knee", 6.0));
        makeup = j.value("makeup", 0.0);
        mix = std::clamp(j.value("mix", 1.0), 0.0, 1.0);
        key = j.value("sidechain", "");
        checkKeys(j, {"threshold", "ratio", "attack", "release", "knee", "makeup", "mix", "sidechain"}, *this);
    }
    double curve(double x) const {   // static gain computer with soft knee, dB in → dB out
        const double over = x - threshold;
        if (2 * over < -knee) return x;
        if (knee > 0 && 2 * std::fabs(over) <= knee) return x + (1 / ratio - 1) * (over + knee / 2) * (over + knee / 2) / (2 * knee);
        return threshold + over / ratio;
    }
    bool process(Audio &a, const FxContext &c, std::string &err) override {
        const double sr = c.job.sampleRate;
        const double att = std::exp(-1.0 / (attackMs * 0.001 * sr)), rel = std::exp(-1.0 / (releaseMs * 0.001 * sr));
        const Audio *det = &a;
        if (!key.empty()) {
            det = c.sidechain ? c.sidechain(key) : nullptr;
            if (!det) { err = "compressor: no sidechain audio from track '" + key + "'"; return false; }
        }
        double g = 0, maxGr = 0;
        for (size_t i = 0; i < a.frames(); ++i) {
            const double x = i < det->frames() ? dsp::linToDb(std::max(std::fabs(det->left[i]), std::fabs(det->right[i]))) : -240.0;
            const double gr = curve(x) - x;
            g = gr < g ? att * g + (1 - att) * gr : rel * g + (1 - rel) * gr;
            maxGr = std::min(maxGr, g);
            const float lin = (float)dbToLin(g + makeup);
            a.left[i] = blend(a.left[i], a.left[i] * lin, mix);
            a.right[i] = blend(a.right[i], a.right[i] * lin, mix);
        }
        if (maxGr < -18 && !intended) warnings.push_back("compressor reached " + std::to_string((int)maxGr) + " dB of gain reduction");
        return true;
    }
};

// inter-sample peak between x[i] and x[i+1] (4x oversampling with a windowed-sinc kernel):
// what a DAC or a lossy encoder will actually reconstruct
inline double interPeak(const std::vector<float> &x, size_t i) {
    static double k[3][8];
    static bool init = false;
    if (!init) {
        for (int p = 0; p < 3; ++p) {
            const double frac = (p + 1) / 4.0;
            for (int t = 0; t < 8; ++t) {
                const double d = (t - 3) - frac, sinc = std::fabs(d) < 1e-9 ? 1 : std::sin(M_PI * d) / (M_PI * d);
                const double w = 0.5 + 0.5 * std::cos(M_PI * d / 4.5);   // Hann window
                k[p][t] = sinc * w;
            }
        }
        init = true;
    }
    const long n = (long)x.size();
    double pk = 0;
    for (int p = 0; p < 3; ++p) {
        double v = 0;
        for (int t = 0; t < 8; ++t) {
            const long j = (long)i + t - 3;
            if (j >= 0 && j < n) v += x[(size_t)j] * k[p][t];
        }
        pk = std::max(pk, std::fabs(v));
    }
    return pk;
}

// ------------------------------------------------------------------------------- limiter
// Look-ahead brickwall: the gain starts falling before a peak arrives, so the output
// never exceeds the ceiling and never clicks.
struct Limiter : Effect {
    double ceiling, releaseMs, lookMs;
    bool truePeak;
    Limiter(const json &j, const Job &) {
        label = "limiter";
        ceiling = j.value("ceiling", -1.0);
        releaseMs = std::max(1.0, j.value("release", 80.0));
        lookMs = std::clamp(j.value("lookahead", 5.0), 0.5, 50.0);
        truePeak = j.value("truePeak", true);
        checkKeys(j, {"ceiling", "release", "lookahead", "truePeak"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate, ceil = dbToLin(ceiling);
        const size_t n = a.frames(), L = std::max<size_t>(1, (size_t)(lookMs * 0.001 * sr));
        std::vector<float> req(n), mn(n);
        for (size_t i = 0; i < n; ++i) {
            double pk = std::max(std::fabs(a.left[i]), std::fabs(a.right[i]));
            if (truePeak && pk > ceil * 0.5) pk = std::max({pk, interPeak(a.left, i), interPeak(a.right, i)});
            req[i] = (float)(pk > ceil ? ceil / pk : 1.0);
        }
        std::deque<size_t> dq;   // forward-looking window minimum over [i, i+L]
        for (size_t ii = n; ii-- > 0;) {
            while (!dq.empty() && req[dq.back()] >= req[ii]) dq.pop_back();
            dq.push_back(ii);
            while (dq.front() > ii + L) dq.pop_front();
            mn[ii] = req[dq.front()];
        }
        const double rel = 1.0 - std::exp(-1.0 / (releaseMs * 0.001 * sr));
        double sum = 0, g = 1, minG = 1, worstAt = 0;
        size_t over3 = 0, over6 = 0;
        const double g3 = dbToLin(-3), g6 = dbToLin(-6);
        const auto &marks = c.job.markers;   // gain reduction per marker section: where the limiting happens
        std::vector<double> secSum(marks.size(), 0.0), secMin(marks.size(), 1.0);
        std::vector<size_t> secCount(marks.size(), 0);
        size_t sec = 0;
        for (size_t i = 0; i < n; ++i) {
            sum += mn[i];
            if (i >= L) sum -= mn[i - L];
            const double avg = sum / (double)std::min(i + 1, L);      // smooth attack ramp
            g = avg < g ? avg : g + (avg - g) * rel;                 // release
            if (g < minG) { minG = g; worstAt = (double)i; }
            over3 += g < g3; over6 += g < g6;
            if (!marks.empty()) {
                while (sec + 1 < marks.size() && i >= (size_t)(marks[sec + 1].sec * sr)) ++sec;
                if (i >= (size_t)(marks[0].sec * sr)) { secSum[sec] += g; ++secCount[sec]; secMin[sec] = std::min(secMin[sec], g); }
            }
            a.left[i] = (float)std::clamp(a.left[i] * g, -ceil, ceil);
            a.right[i] = (float)std::clamp(a.right[i] * g, -ceil, ceil);
        }
        // a lone transient and sustained crushing both reach -8 dB; how long it lasts tells them apart
        const double pct3 = n ? 100.0 * over3 / n : 0, pct6 = n ? 100.0 * over6 / n : 0;
        if ((dsp::linToDb(minG) < -8 || pct6 > 10) && !intended) {
            char buf[260];
            std::snprintf(buf, sizeof buf, "limiter: up to %.1f dB of gain reduction (at %.2f s); more than 3 dB for %.1f%% of the time, more than 6 dB for %.1f%%%s",
                          -dsp::linToDb(minG), worstAt / sr, pct3, pct6,
                          pct6 > 10 ? ": sustained, the input is too hot (lower the faders or the loudness target)" : ": brief peaks, usually fine");
            std::string w = buf, per;
            for (size_t m = 0; m < marks.size(); ++m) {
                if (!secCount[m]) continue;
                const double avg = -dsp::linToDb(secSum[m] / secCount[m]), mx = -dsp::linToDb(secMin[m]);
                if (mx < 1) continue;
                char s2[120];
                std::snprintf(s2, sizeof s2, "%s%s %.1f avg / %.1f max", per.empty() ? "" : ", ", marks[m].name.c_str(), avg, mx);
                per += s2;
            }
            if (!per.empty()) w += ". Per section (dB): " + per;
            warnings.push_back(w);
        }
        return true;
    }
};

// ------------------------------------------------------------------------------ saturate
struct Saturate : Effect {
    Envelope drive, mix;
    Saturate(const json &j, const Job &job) {
        label = "saturate";
        drive = param(j, "drive", 6, job.tempo);
        mix = param(j, "mix", 1, job.tempo);
        checkKeys(j, {"drive", "mix"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        for (size_t i = 0; i < a.frames(); ++i) {
            const double t = i / sr, k = dbToLin(drive.at(t)), norm = 1.0 / std::tanh(k), m = mix.at(t);
            a.left[i] = blend(a.left[i], std::tanh(a.left[i] * k) * norm, m);
            a.right[i] = blend(a.right[i], std::tanh(a.right[i] * k) * norm, m);
        }
        return true;
    }
};

// ---------------------------------------------------------------------------------- clip
// Soft clipper: linear up to the knee, then a tanh curve that never passes the ceiling. Shaves a
// 909 kick's or a clap's first milliseconds, which a limiter would turn into pumping of the whole mix.
struct Clip : Effect {
    Envelope drive;
    double ceiling, knee;
    Clip(const json &j, const Job &job) {
        label = "clip";
        drive = param(j, "drive", 0, job.tempo);
        ceiling = j.value("ceiling", -1.0);
        knee = std::clamp(j.value("knee", 0.5), 0.01, 1.0);
        if (j.contains("kneeDb"))   // where shaping starts, in dB under the ceiling (3 = 3 dB below it)
            knee = std::clamp(1.0 - dbToLin(-std::max(0.1, j["kneeDb"].get<double>())), 0.01, 1.0);
        checkKeys(j, {"drive", "ceiling", "knee", "kneeDb"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate, ceil = dbToLin(ceiling), k = knee * ceil, lin = ceil - k;
        size_t shaped = 0, sounding = 0;
        auto shape = [&](float x) {
            const double ax = std::fabs(x);
            if (ax <= lin) return (double)x;
            ++shaped;
            return std::copysign(lin + k * std::tanh((ax - lin) / k), (double)x);
        };
        for (size_t i = 0; i < a.frames(); ++i) {
            const double g = dbToLin(drive.at(i / sr));
            const float l = (float)(a.left[i] * g), r = (float)(a.right[i] * g);
            if (std::fabs(l) > 1e-4 || std::fabs(r) > 1e-4) ++sounding;
            a.left[i] = (float)shape(l);
            a.right[i] = (float)shape(r);
        }
        // shaping a fifth of the samples is distortion, not peak control (shaped counts both channels)
        if (sounding && shaped > 2 * sounding / 5 && !intended) {
            const double kneeDb = -dsp::linToDb(1.0 - knee);
            char buf[240];
            std::snprintf(buf, sizeof buf, "clip: %.0f%% of the sounding samples are shaped (the curve starts %.1f dB under the ceiling): this is "
                          "distortion now; %s", 100.0 * shaped / (2.0 * sounding), kneeDb,
                          kneeDb > 2.5 ? "narrow the knee (\"kneeDb\": 2), raise the ceiling or send less level in"
                                       : "raise the ceiling or send less level in (the knee is already narrow)");
            warnings.push_back(buf);
        }
        return true;
    }
};

// -------------------------------------------------------------------------------- chorus
struct Chorus : Effect {
    double rate, depthMs, delayMs, spread;
    Envelope mix;
    Chorus(const json &j, const Job &job) {
        label = "chorus";
        rate = j.value("rate", 0.3);
        depthMs = std::max(0.0, j.value("depth", 4.0));
        delayMs = std::max(0.0, j.value("delay", 14.0));
        spread = j.value("spread", 0.25);   // the right side's sweep that far into its cycle (0.5: opposite, a widener)
        mix = param(j, "mix", 0.35, job.tempo);
        checkKeys(j, {"rate", "depth", "delay", "spread", "mix"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        dsp::DelayLine L, R;
        const size_t cap = (size_t)((delayMs + depthMs + 5) * 0.001 * sr);
        const double off = 2 * dsp::kPi * spread;
        L.resize(cap); R.resize(cap);
        double ph = 0;
        const double inc = 2 * dsp::kPi * rate / sr;
        for (size_t i = 0; i < a.frames(); ++i) {
            L.push(a.left[i]); R.push(a.right[i]);
            ph += inc;
            const double dl = (delayMs + depthMs * 0.5 * (1 + std::sin(ph))) * 0.001 * sr;
            const double dr = (delayMs + depthMs * 0.5 * (1 + std::sin(ph + off))) * 0.001 * sr;
            const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
            a.left[i] = blend(a.left[i], L.tap(dl), m);
            a.right[i] = blend(a.right[i], R.tap(dr), m);
        }
        return true;
    }
};

// --------------------------------------------------------------------------------- width
struct Width : Effect {
    Envelope amount;
    double monoBelow = 0;   // Hz: the side signal is high-passed here, so the low end is mono (0 = off)
    Width(const json &j, const Job &job) {
        label = "width";
        amount = param(j, "amount", 1, job.tempo);
        monoBelow = std::clamp(j.value("monoBelow", 0.0), 0.0, 1000.0);
        checkKeys(j, {"amount", "monoBelow"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        dsp::Biquad h1, h2;   // 24 dB/oct on the side signal
        if (monoBelow > 0) { h1.set(dsp::Biquad::HighPass, monoBelow, 0.7071, 0, sr); h2 = h1; }
        // energy in and out per 0.25 s: narrowing toward mono removes the side signal, and a wide or
        // anti-phase input (a stereo reverb reads correlation < 0) then mostly vanishes
        const size_t hop = (size_t)(0.25 * sr);
        std::vector<double> ein((a.frames() + hop - 1) / hop, 0), eout(ein.size(), 0);
        for (size_t i = 0; i < a.frames(); ++i) {
            ein[i / hop] += (double)a.left[i] * a.left[i] + (double)a.right[i] * a.right[i];
            const double w = amount.at(i / sr), m = (a.left[i] + a.right[i]) * 0.5;
            double s = (a.left[i] - a.right[i]) * 0.5 * w;
            eout[i / hop] += 2 * (m * m + s * s);   // what narrowing leaves; the low side monoBelow removes is meant to go
            if (monoBelow > 0) s = h2.process(h1.process(s));
            a.left[i] = (float)(m + s); a.right[i] = (float)(m - s);
        }
        // 1 s windows where the input sounds (above -60 dBFS) and narrowing takes 3 dB or more (half the energy,
        // so more side than mid came in) away; overlapping windows merge into one stretch
        const double floor = 2.0 * hop * 1e-6;
        const size_t span = 4;
        std::vector<bool> lost(ein.size(), false);
        for (size_t w = 0; w + span <= ein.size(); ++w) {
            double si = 0, so = 0;
            for (size_t k = w; k < w + span; ++k) { si += ein[k]; so += eout[k]; }
            if (si > span * floor && so < si * 0.5) for (size_t k = w; k < w + span; ++k) lost[k] = true;
        }
        for (size_t w = 0; w < ein.size();) {
            if (!lost[w]) { ++w; continue; }
            size_t e = w;
            double si = 0, so = 0;
            while (e < ein.size() && lost[e]) { si += ein[e]; so += eout[e]; ++e; }
            if (e + span < ein.size()) {   // a collapse that runs into the end of the song is an ending, not a hole
                const double t0 = w * 0.25, t1 = e * 0.25, f0 = t0 + c.job.leadIn, f1 = t1 + c.job.leadIn;
                const double loss = 10 * std::log10(si / std::max(so, 1e-30));
                const int b0 = c.job.meter.barIndex(c.job.tempo.secToBeat(t0)) + 1, b1 = c.job.meter.barIndex(c.job.tempo.secToBeat(t1 - 1e-6)) + 1;
                char buf[400], amount[32], bars[32];
                if (loss > 60) std::snprintf(amount, sizeof amount, "all");
                else std::snprintf(amount, sizeof amount, "%.0f dB", loss);
                if (b0 == b1) std::snprintf(bars, sizeof bars, "bar %d", b0);
                else std::snprintf(bars, sizeof bars, "bars %d-%d", b0, b1);
                std::snprintf(buf, sizeof buf, "width: narrowing removes %s of the signal for %.1f s (%s, %d:%04.1f-%d:%04.1f in the file): "
                              "what comes in there is mostly side (stereo) energy, e.g. a wide or anti-phase reverb, and it vanishes toward mono; "
                              "narrow less, or narrow before the reverb", amount, t1 - t0, bars,
                              (int)(f0 / 60), std::fmod(f0, 60.0), (int)(f1 / 60), std::fmod(f1, 60.0));
                warnings.push_back(buf);
            }
            w = e;
        }
        return true;
    }
};

// ---------------------------------------------------------------------------------- duck
// Sidechain-style pumping keyed from another track's notes (deterministic, no detector).
struct Duck : Effect {
    std::string trigger;
    std::vector<int> keys;
    double attackMs, holdMs, releaseMs;
    Envelope depthDb;
    Duck(const json &j, const Job &job, std::string &err) {
        label = "duck";
        trigger = j.value("trigger", "");
        if (trigger.empty()) err = "duck needs \"trigger\": the name of the track whose notes cause ducking";
        for (auto &k : j.value("keys", json::array())) keys.push_back(parseKey(k));
        depthDb = param(j, "depth", 8.0, job.tempo);   // dB of ducking, automatable (e.g. to 0 as the kick fades out)
        attackMs = std::max(0.5, j.value("attack", 8.0));
        holdMs = std::max(0.0, j.value("hold", 20.0));
        releaseMs = std::max(5.0, j.value("release", 180.0));
        checkKeys(j, {"trigger", "keys", "depth", "attack", "hold", "release"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &err) override {
        const Track *src = nullptr;
        for (const auto &t : c.job.tracks) if (t.name == trigger) src = &t;
        if (!src) { err = "duck: no track named '" + trigger + "'"; return false; }
        std::vector<double> times;
        for (const auto &n : src->notes)
            if (keys.empty() || std::find(keys.begin(), keys.end(), n.key) != keys.end()) times.push_back(n.start);
        std::sort(times.begin(), times.end());
        if (times.empty()) { warnings.push_back("duck: trigger track '" + trigger + "' has no matching notes"); return true; }
        const double sr = c.job.sampleRate, att = attackMs / 1000, hold = holdMs / 1000, rel = releaseMs / 1000;
        size_t k = 0;
        for (size_t i = 0; i < a.frames(); ++i) {
            const double t = i / sr;
            while (k + 1 < times.size() && times[k + 1] <= t) ++k;
            double amount = 0;   // 0 = no duck, 1 = full depth
            for (size_t m = (k > 0 ? k - 1 : 0); m <= k; ++m) {
                const double dt = t - times[m];
                if (dt < 0) continue;
                double v;
                if (dt < att) v = dt / att;
                else if (dt < att + hold) v = 1;
                else if (dt < att + hold + rel) { const double r = (dt - att - hold) / rel; v = 1 - r * r * (3 - 2 * r); }
                else v = 0;
                amount = std::max(amount, v);
            }
            const float g = (float)dbToLin(-std::fabs(depthDb.at(t)) * amount);
            a.left[i] *= g; a.right[i] *= g;
        }
        return true;
    }
};

// ------------------------------------------------------------------------- CLAP plugin
} // namespace

PluginSetup pluginEffectSetup(const json &j, const Job &job) {
    PluginSetup setup;
    setup.spec = j.value("plugin", "");
    if (j.contains("state") && !j["state"].is_null()) {
        const auto &s = j["state"];
        setup.stateFile = s.is_string() ? s.get<std::string>() : s.at("file").get<std::string>();
        setup.stateFormat = s.is_object() ? s.value("format", "auto") : "auto";
        if (fs::path(setup.stateFile).is_relative()) setup.stateFile = (fs::path(job.baseDir) / setup.stateFile).string();
    }
    const json params = j.value("params", json::object());
    for (auto &[k, v] : params.items()) setup.params.push_back(v.is_string() ? ParamSetting{k, 0, v.get<std::string>()} : ParamSetting{k, v.get<double>(), ""});
    if (j.contains("automate"))
        for (auto &[k, v] : j["automate"].items())
            if (k != "mix") setup.automation.push_back({k, Envelope::parse(v, job.tempo, false, true)});   // lowercase "mix" is the host dry/wet
    setup.warmup = j.value("warmup", -1.0);
    setup.preset = j.value("preset", "");
    return setup;
}

namespace {

struct PluginFx : Effect {
    PluginSetup setup;
    Envelope mix;
    bool mixAutomated = false;
    std::string key;   // "sidechain": a track's audio into the plugin's sidechain input
    bool hostMixAutomated = false;
    bool optional = false;   // "optional": a plugin that isn't installed (or won't load) is left out with a warning
    PluginFx(const json &j, const Job &job, std::string &err) {
        setup = pluginEffectSetup(j, job);
        label = setup.spec;
        hostMixAutomated = j.contains("automate") && j["automate"].contains("mix");
        mix = param(j, "mix", 1, job.tempo);
        mixAutomated = (j.contains("automate") && j["automate"].contains("mix")) || (j.contains("lfo") && j["lfo"].contains("mix"));
        key = j.value("sidechain", "");
        if (j.contains("optional")) {
            if (j["optional"].is_boolean()) optional = j["optional"].get<bool>();
            else warnings.push_back(setup.spec + ": \"optional\" must be true or false; ignored");
        }
        (void)err;
    }
    bool process(Audio &a, const FxContext &c, std::string &err) override {
        setup.verbose = c.verbose;
        OpenedPlugin p;
        if (!openPlugin(setup, "effect " + setup.spec, p, err)) {
            if (optional) {   // left out: the sound passes through
                warnings.push_back(setup.spec + " is optional and can't play here, left out: " + err);
                err.clear();
                return true;
            }
            for (auto &[k, _] : setup.automation)
                if (k != "mix" && k.size() == 3 && std::tolower((unsigned char)k[0]) == 'm' && std::tolower((unsigned char)k[1]) == 'i' &&
                    std::tolower((unsigned char)k[2]) == 'x' && err.find("no parameter '" + k + "'") != std::string::npos)
                    err += "; the host dry/wet is automated as lowercase \"mix\" (case-sensitive there)";
            return false;
        }
        label = p.name;
        if (hostMixAutomated) {   // "mix" vs the plugin's own "Mix": the key is case-sensitive here, easy to mix up
            ParamInfo pi;
            if (p.plugin->findParam("mix", pi))
                warnings.push_back(p.name + ": automate \"mix\" (lowercase) moves the host dry/wet, not the plugin's own '" + pi.name +
                                   "' parameter; write \"" + (pi.name == "mix" ? "#" + std::to_string(pi.id) : pi.name) + "\" to automate that one");
        }
        for (const auto &au : p.autos) {   // the curves as the plugin reads them (text resolved), with the parameter's range
            ParamInfo pi;
            Curve cv{au.name, au.env};
            if (p.plugin->findParam("#" + std::to_string(au.id), pi)) { cv.lo = std::min(pi.min, pi.max); cv.hi = std::max(pi.min, pi.max); }
            curves.push_back(cv);
        }
        if (mixAutomated) curves.push_back({"mix", mix, 0, 1});
        Audio wet;
        wet.resize(a.frames());
        if (!key.empty()) {
            p.plugin->sidechain = c.sidechain ? c.sidechain(key) : nullptr;
            if (!p.plugin->sidechain) { err = "effect " + p.name + ": no sidechain audio from track '" + key + "'"; return false; }
        }
        if (!runPlugin(c.job, p, {}, &a, wet, err)) { err = "effect " + p.name + ": " + err; return false; }
        if (!key.empty() && !p.plugin->sidechainConnected)
            warnings.push_back(p.name + " has no sidechain input, so \"sidechain\": \"" + key + "\" is ignored");
        latencySamples = p.plugin->latencySamples;
        for (auto &w : p.warnings) warnings.push_back(w);
        {   // an effect whose output is just a scaled copy of its input did nothing audible but change the
            // level: typically an unlicensed or demo-mode plugin, or a preset the plugin ignored
            double xy = 0, xx = 0, yy = 0;
            for (size_t i = 0; i < a.frames(); ++i)
                for (int ch = 0; ch < 2; ++ch) {
                    const double x = ch ? a.right[i] : a.left[i], y = ch ? wet.right[i] : wet.left[i];
                    xy += x * y; xx += x * x; yy += y * y;
                }
            if (xx > 1e-6 && yy > 1e-9) {
                const double k = xy / xx, residual = std::max(0.0, yy - k * xy);
                if (residual < yy * 1e-4)
                    warnings.push_back(p.name + " only changed the level (" + std::to_string((int)std::lround(dsp::linToDb(std::fabs(k)))) +
                                       " dB) and otherwise passed the audio through unchanged: licence or demo mode, bypass, or a preset it ignored?");
            } else if (xx > 1e-6 && yy <= 1e-9) warnings.push_back(p.name + " output silence");
        }
        const double sr = c.job.sampleRate;
        for (size_t i = 0; i < a.frames(); ++i) {
            const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
            a.left[i] = blend(a.left[i], wet.left[i], m);
            a.right[i] = blend(a.right[i], wet.right[i], m);
        }
        return true;
    }
};


// ------------------------------------------------------------------------------ modulation
// Tempo-synced or free LFO settings shared by tremolo, vibrato and rotary: "rate" (Hz or "1/8"),
// "shape", "phase".
Lfo lfoFrom(const json &j, const Job &job, const char *defRate) {
    json spec = {{"rate", j.contains("rate") ? j["rate"] : json(defRate)}, {"shape", j.value("shape", "sine")},
                 {"phase", j.value("phase", 0.0)}, {"depth", 1.0}};
    if (spec["rate"].is_string() && spec["rate"].get<std::string>().find('/') == std::string::npos)
        spec["rate"] = std::stod(spec["rate"].get<std::string>());
    return Lfo::parse(spec, job.tempo);
}

// tremolo / autopan: amplitude LFO; "spread" offsets the right channel's phase (0.5 = autopan)
struct Tremolo : Effect {
    Lfo lfo;
    Envelope depth;
    double spread;
    Tremolo(const json &j, const Job &job) {
        label = "tremolo";
        lfo = lfoFrom(j, job, "1/8");
        depth = param(j, "depth", 0.5, job.tempo);
        spread = j.value("spread", 0.0);
        checkKeys(j, {"rate", "shape", "phase", "depth", "spread"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        Lfo right = lfo;
        right.phase += spread;
        for (size_t i = 0; i < a.frames(); ++i) {
            const double t = i / sr, d = std::clamp(depth.at(t), 0.0, 1.0);
            a.left[i] *= (float)(1 - d * (0.5 - 0.5 * lfo.wave(t)));
            a.right[i] *= (float)(1 - d * (0.5 - 0.5 * right.wave(t)));
        }
        return true;
    }
};

// pan: balance a stereo signal (automatable, LFO-able "position" -1..1)
struct Pan : Effect {
    Envelope position;
    Pan(const json &j, const Job &job) { label = "pan"; position = param(j, "position", 0, job.tempo); checkKeys(j, {"position"}, *this); }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        double pl = 1, pr = 1;
        for (size_t i = 0; i < a.frames(); ++i) {
            if (i % 32 == 0) {
                const double ang = (std::clamp(position.at(i / sr), -1.0, 1.0) + 1.0) * dsp::kPi / 4.0;
                pl = std::cos(ang) * M_SQRT2; pr = std::sin(ang) * M_SQRT2;
            }
            a.left[i] *= (float)std::min(1.0, pl); a.right[i] *= (float)std::min(1.0, pr);
        }
        return true;
    }
};

// gate: a rhythmic step pattern ("x-x-xx--", digits 0-9 for levels) or note-keyed from a track
// ("trigger", like duck: opens on each note for "hold" ms), e.g. an 80s gated reverb
struct Gate : Effect {
    std::string pattern, trigger;
    std::vector<int> keys;
    double stepBeats, attackMs, holdMs, releaseMs, floorDb;
    bool level = false;                 // "threshold": opens on its own input's level (a noise gate)
    double thresholdDb = -40, hysteresisDb = -3, lookaheadMs = 0;
    Envelope mix;
    Gate(const json &j, const Job &job, std::string &err) {
        label = "gate";
        pattern = j.value("pattern", "");
        trigger = j.value("trigger", "");
        level = j.contains("threshold");
        if ((int)!pattern.empty() + (int)!trigger.empty() + (int)level != 1)
            err = "gate needs one of \"pattern\" (e.g. \"x-x-xx--\"), \"trigger\" (a track name) or \"threshold\" (dB: a noise gate)";
        thresholdDb = j.value("threshold", -40.0);
        hysteresisDb = -std::fabs(j.value("hysteresis", 3.0));
        lookaheadMs = std::clamp(j.value("lookahead", 0.0), 0.0, 20.0);
        const auto &st = j.contains("step") ? j["step"] : json("1/16");
        stepBeats = st.is_number() ? st.get<double>() : Lfo::noteBeats(st.get<std::string>());
        for (auto &k : j.value("keys", json::array())) keys.push_back(parseKey(k));
        attackMs = std::max(0.1, j.value("attack", 1.0));
        holdMs = std::max(0.0, j.value("hold", 120.0));
        releaseMs = std::max(0.5, j.value("release", 15.0));
        floorDb = -std::fabs(j.value("depth", 80.0));
        mix = param(j, "mix", 1, job.tempo);
        checkKeys(j, {"pattern", "trigger", "keys", "step", "attack", "hold", "release", "depth", "mix", "threshold", "hysteresis", "lookahead"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &err) override {
        const double sr = c.job.sampleRate, floor = dbToLin(floorDb);
        if (level) {   // a noise gate: opens when the input (peak, both channels, read `lookahead` early) passes the threshold, closes once
                       // it falls `hysteresis` under it and `hold` has passed
            const double att = 1.0 - std::exp(-1.0 / (attackMs * 0.001 * sr)), rel = 1.0 - std::exp(-1.0 / (releaseMs * 0.001 * sr));
            const double open = dbToLin(thresholdDb), close = dbToLin(thresholdDb + hysteresisDb), detRel = std::exp(-1.0 / (0.005 * sr));
            const size_t ahead = (size_t)std::lround(lookaheadMs * 0.001 * sr), n = a.frames(), holdN = (size_t)(holdMs * 0.001 * sr);
            double det = 0, g = floor;
            bool isOpen = false;
            size_t heldUntil = 0;
            for (size_t i = 0; i < n; ++i) {
                const size_t j = std::min(n - 1, i + ahead);
                det = std::max((double)std::max(std::fabs(a.left[j]), std::fabs(a.right[j])), det * detRel);
                if (det >= open) { isOpen = true; heldUntil = i + holdN; }
                else if (isOpen && det < close && i >= heldUntil) isOpen = false;
                const double target = isOpen ? 1.0 : floor;
                g += (target - g) * (target > g ? att : rel);
                const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
                a.left[i] = blend(a.left[i], a.left[i] * g, m);
                a.right[i] = blend(a.right[i], a.right[i] * g, m);
            }
            return true;
        }
        std::vector<double> times;
        if (!trigger.empty()) {
            const Track *src = nullptr;
            for (const auto &t : c.job.tracks) if (t.name == trigger) src = &t;
            if (!src) { err = "gate: no track named '" + trigger + "'"; return false; }
            for (const auto &n : src->notes)
                if (keys.empty() || std::find(keys.begin(), keys.end(), n.key) != keys.end()) times.push_back(n.start);
            std::sort(times.begin(), times.end());
        }
        const double att = 1.0 - std::exp(-1.0 / (attackMs * 0.001 * sr)), rel = 1.0 - std::exp(-1.0 / (releaseMs * 0.001 * sr));
        double g = floor;
        size_t k = 0;
        for (size_t i = 0; i < a.frames(); ++i) {
            const double t = i / sr;
            double target;
            if (!pattern.empty()) {
                const double beat = c.job.tempo.secToBeat(t);
                const long step = (long)std::floor(beat / stepBeats);
                const char ch = pattern[(size_t)(((step % (long)pattern.size()) + (long)pattern.size()) % (long)pattern.size())];
                target = ch == 'x' || ch == 'X' ? 1.0 : (ch >= '0' && ch <= '9') ? (ch - '0') / 9.0 : 0.0;
                target = floor + (1 - floor) * target;
            } else {
                while (k < times.size() && times[k] <= t) ++k;
                target = k > 0 && t - times[k - 1] < holdMs * 0.001 ? 1.0 : floor;
            }
            g += (target - g) * (target > g ? att : rel);
            const double m = mix.constant() ? mix.at(0) : mix.at(t);
            a.left[i] = blend(a.left[i], a.left[i] * g, m);
            a.right[i] = blend(a.right[i], a.right[i] * g, m);
        }
        return true;
    }
};

// guitar amp: a tightening high-pass and a mid push, two tube stages (the first bent off centre for even harmonics), a
// tone stack, a power stage and a speaker cabinet. The stages run at 4x the rate through linear-phase FIRs, so high gain
// adds the amp's harmonics and not their aliases; what the filters delay is taken back.
struct Amp : Effect {
    Envelope drive, mix;
    double tight, bass, mid, treble, presence, level;
    std::string cab;
    Amp(const json &j, const Job &job) {
        label = "amp";
        drive = param(j, "drive", 30, job.tempo);
        mix = param(j, "mix", 1, job.tempo);
        tight = std::max(10.0, j.value("tight", 100.0));
        bass = j.value("bass", 0.0); mid = j.value("mid", 0.0); treble = j.value("treble", 0.0);
        presence = j.value("presence", 0.0); level = j.value("level", 0.0);
        cab = j.value("cab", std::string("4x12"));
        if (cab != "4x12" && cab != "1x12" && cab != "none") throw std::runtime_error("amp: \"cab\" is 4x12, 1x12 or none");
        checkKeys(j, {"drive", "mix", "tight", "bass", "mid", "treble", "presence", "level", "cab"}, *this);
    }
    void run(std::vector<float> &x, double sr) const {
        constexpr int kOver = 4, kHalf = 16, kTaps = 2 * kHalf * kOver + 1;   // each FIR delays by kHalf samples of the song's rate
        static const std::vector<double> fir = [] {
            std::vector<double> h((size_t)kTaps);
            double sum = 0;
            for (int i = 0; i < kTaps; ++i) {
                const double d = (i - (kTaps - 1) / 2.0) * 0.92 / kOver, w = 2 * dsp::kPi * i / (kTaps - 1);
                h[(size_t)i] = (std::fabs(d) < 1e-9 ? 1.0 : std::sin(dsp::kPi * d) / (dsp::kPi * d)) * (0.42 - 0.5 * std::cos(w) + 0.08 * std::cos(2 * w));
                sum += h[(size_t)i];
            }
            for (double &v : h) v /= sum;
            return h;
        }();
        using B = dsp::Biquad;
        const double osr = sr * kOver;
        B pre[3], mid1[2], tone[3], speaker[6];
        pre[0].set(B::HighPass, tight, 0.8, 0, sr); pre[1].set(B::Peak, 750, 0.6, 5, sr);
        pre[2].set(B::HighShelf, 1400, 0.6, 10, sr);   // the bright cap: the pick and the top strings drive the first stage hardest
        mid1[0].set(B::HighPass, 70, 0.707, 0, osr); mid1[1].set(B::LowPass, 9000, 0.6, 0, osr);
        tone[0].set(B::LowShelf, 150, 0.707, bass, osr); tone[1].set(B::Peak, 650, 0.7, mid, osr); tone[2].set(B::HighShelf, 2200, 0.707, treble, osr);
        int speakers = 0;
        auto add = [&](B::Type t, double f, double q, double db) { speaker[speakers++].set(t, f, q, db, sr); };
        if (cab == "4x12") {
            add(B::HighPass, 72, 0.8, 0); add(B::Peak, 115, 1, 3); add(B::Peak, 420, 0.8, -5); add(B::Peak, 2900, 0.8, 7 + presence);
            add(B::LowPass, 5600, 0.9, 0); add(B::LowPass, 6500, 0.65, 0);
        } else if (cab == "1x12") {
            add(B::HighPass, 105, 0.8, 0); add(B::Peak, 500, 0.8, -2); add(B::Peak, 2200, 0.8, 5 + presence); add(B::LowPass, 6000, 0.8, 0); add(B::LowPass, 7000, 0.6, 0);
        } else if (presence != 0) add(B::Peak, 3000, 0.8, presence);
        const double bias = 0.25, rest = std::tanh(bias), out = 0.4 * dbToLin(level);
        const long n = (long)x.size();
        std::vector<double> in((size_t)kHalf * 2 + 1, 0.0), up((size_t)kTaps, 0.0);   // the last inputs and the last 4x samples, as rings
        size_t ip = 0, uq = 0;
        long silent = 0;
        std::vector<float> dry = x;
        for (long i = 0; i < n + 2 * kHalf; ++i) {
            double v = i < n ? dry[(size_t)i] : 0;
            silent = std::fabs(v) < 1e-7 ? silent + 1 : 0;
            if (silent > (long)sr) { if (i >= 2 * kHalf) x[(size_t)(i - 2 * kHalf)] = 0; continue; }   // a rest longer than the tail
            for (B &b : pre) v = b.process(v);
            ip = (ip + 1) % in.size(); in[ip] = v;
            const double g = drive.constant() ? drive.at(0) : drive.at(std::min(i, n - 1) / sr), g1 = dbToLin(0.6 * g), g2 = dbToLin(0.4 * g);
            for (int p = 0; p < kOver; ++p) {
                double u = 0;
                for (size_t k = 0, at = ip; k < in.size(); ++k, at = at ? at - 1 : in.size() - 1) {
                    const size_t t = k * kOver + (size_t)p;
                    if (t < (size_t)kTaps) u += fir[t] * in[at];
                }
                u = std::tanh(u * kOver * g1 + bias) - rest;
                for (B &b : mid1) u = b.process(u);
                u = std::tanh(u * g2);
                for (B &b : tone) u = b.process(u);
                uq = (uq + 1) % up.size(); up[uq] = std::tanh(1.3 * u);
                if (p == 0 && i >= 2 * kHalf) {   // back to the song's rate
                    double y = 0;
                    for (size_t k = 0, at = uq; k < up.size(); ++k, at = at ? at - 1 : up.size() - 1) y += fir[k] * up[at];
                    for (int s = 0; s < speakers; ++s) y = speaker[s].process(y);
                    x[(size_t)(i - 2 * kHalf)] = (float)(y * out);
                }
            }
        }
        for (long i = 0; i < n; ++i) x[(size_t)i] = blend(dry[(size_t)i], x[(size_t)i], mix.constant() ? mix.at(0) : mix.at(i / sr));
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const bool mono = a.left == a.right;
        run(a.left, c.job.sampleRate);
        if (mono) a.right = a.left; else run(a.right, c.job.sampleRate);
        return true;
    }
};

// phaser: a cascade of first-order all-pass stages whose corner sweeps between floor and ceiling (exponentially, a sine
// LFO per channel, the right one `spread` of a cycle on), mixed with the dry signal into notches; feedback around it
struct Phaser : Effect {
    double rate, floorHz, ceilingHz, feedback, spread;
    int stages;
    Envelope mix;
    Phaser(const json &j, const Job &job) {
        label = "phaser";
        const auto &rt = j.contains("rate") ? j["rate"] : json(0.5);
        rate = rt.is_number() ? rt.get<double>() : 1.0 / std::max(1e-6, job.tempo.beatToSec(Lfo::noteBeats(rt.get<std::string>())) - job.tempo.beatToSec(0));
        floorHz = std::max(20.0, j.value("floor", 200.0));
        ceilingHz = std::max(floorHz * 1.01, j.value("ceiling", 4000.0));
        stages = std::clamp(j.value("stages", 6), 2, 24);
        feedback = std::clamp(j.value("feedback", 0.3), -0.95, 0.95);
        spread = j.value("spread", 0.25);
        mix = param(j, "mix", 0.5, job.tempo);
        checkKeys(j, {"rate", "floor", "ceiling", "stages", "feedback", "spread", "mix"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate, ratio = std::log(ceilingHz / floorHz);
        for (int ch = 0; ch < 2; ++ch) {
            auto &x = ch ? a.right : a.left;
            std::vector<double> xs((size_t)stages, 0.0), ys((size_t)stages, 0.0);
            double last = 0, coef = 0;
            for (size_t i = 0; i < x.size(); ++i) {
                if (i % 16 == 0) {   // the corner frequency, refreshed every 16 samples
                    const double lfo = 0.5 + 0.5 * std::sin(2 * dsp::kPi * (rate * i / sr + (ch ? spread : 0.0)));
                    const double t = std::tan(dsp::kPi * std::min(floorHz * std::exp(ratio * lfo), sr * 0.45) / sr);
                    coef = (t - 1) / (t + 1);
                }
                double v = x[i] + feedback * last;
                for (int k = 0; k < stages; ++k) {   // y = coef x + x[n-1] - coef y[n-1]
                    const double y = coef * v + xs[(size_t)k] - coef * ys[(size_t)k];
                    xs[(size_t)k] = v; ys[(size_t)k] = y; v = y;
                }
                last = v;
                const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
                x[i] = blend(x[i], v, m);
            }
        }
        return true;
    }
};

// rotary speaker (Leslie): horn above ~800 Hz, drum below, each spinning with its own inertia;
// "speed" 0 = chorale (slow), 1 = tremolo (fast), automatable
struct Rotary : Effect {
    Envelope speed, mix;
    double hornSlow, hornFast, drumSlow, drumFast, crossover;
    Rotary(const json &j, const Job &job) {
        label = "rotary";
        speed = param(j, "speed", 0, job.tempo);
        mix = param(j, "mix", 1, job.tempo);
        hornSlow = j.value("hornSlow", 0.8); hornFast = j.value("hornFast", 6.7);
        drumSlow = j.value("drumSlow", 0.7); drumFast = j.value("drumFast", 5.8);
        crossover = j.value("crossover", 800.0);
        checkKeys(j, {"speed", "mix", "hornSlow", "hornFast", "drumSlow", "drumFast", "crossover"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        Biquad lp, hp;
        lp.set(Biquad::LowPass, crossover, 0.7071, 0, sr);
        hp.set(Biquad::HighPass, crossover, 0.7071, 0, sr);
        dsp::DelayLine hornL, hornR, drum;
        const size_t cap = (size_t)(0.004 * sr) + 8;
        hornL.resize(cap); hornR.resize(cap); drum.resize(cap);
        double hornHz = hornSlow, drumHz = drumSlow, hph = 0, dph = 0;
        const double hornAcc = 1.0 - std::exp(-1.0 / (0.7 * sr)), drumAcc = 1.0 - std::exp(-1.0 / (3.5 * sr));   // inertia
        for (size_t i = 0; i < a.frames(); ++i) {
            const double t = i / sr, sp = std::clamp(speed.at(t), 0.0, 1.0);
            hornHz += (hornSlow + (hornFast - hornSlow) * sp - hornHz) * hornAcc;
            drumHz += (drumSlow + (drumFast - drumSlow) * sp - drumHz) * drumAcc;
            hph += 2 * dsp::kPi * hornHz / sr;
            dph += 2 * dsp::kPi * drumHz / sr;
            const double in = (a.left[i] + a.right[i]) * 0.5;
            const double lo = lp.process(in), hi = hp.process(in);
            hornL.push(hi); hornR.push(hi); drum.push(lo);
            // horn: doppler (moving delay), amplitude and stereo position follow the rotation
            const double hs = std::sin(hph), hc = std::cos(hph);
            const double hl = hornL.tap(2 + 0.0012 * sr * (1 + hs)) * (0.75 + 0.25 * hc);
            const double hr = hornR.tap(2 + 0.0012 * sr * (1 - hs)) * (0.75 - 0.25 * hc);
            const double ds = std::sin(dph);
            const double d = drum.tap(2 + 0.0004 * sr * (1 + ds)) * (0.85 + 0.15 * ds);
            const double m = mix.constant() ? mix.at(0) : mix.at(t);
            a.left[i] = blend(a.left[i], d + hl * 1.1, m);
            a.right[i] = blend(a.right[i], d + hr * 1.1, m);
        }
        return true;
    }
};

// auto-wah: an envelope follower sweeps a resonant band-pass (or low-pass) between min and max
struct AutoWah : Effect {
    double minHz, maxHz, q, sensDb, attackMs, releaseMs;
    Biquad::Type type;
    Envelope mix;
    AutoWah(const json &j, const Job &job, std::string &err) {
        label = "autowah";
        minHz = j.value("min", 350.0); maxHz = j.value("max", 2800.0);
        q = j.value("resonance", 3.0);
        sensDb = j.value("sensitivity", 0.0);
        attackMs = std::max(0.5, j.value("attack", 6.0));
        releaseMs = std::max(1.0, j.value("release", 120.0));
        const std::string mode = j.value("mode", "bandpass");
        if (mode == "bandpass") type = Biquad::BandPass;
        else if (mode == "lowpass") type = Biquad::LowPass;
        else err = "autowah mode must be bandpass or lowpass";
        mix = param(j, "mix", 1, job.tempo);
        checkKeys(j, {"min", "max", "resonance", "sensitivity", "attack", "release", "mode", "mix"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        const double att = 1.0 - std::exp(-1.0 / (attackMs * 0.001 * sr)), rel = 1.0 - std::exp(-1.0 / (releaseMs * 0.001 * sr));
        Biquad fl, fr;
        double env = 0;
        const double gainComp = type == Biquad::BandPass ? std::sqrt(q) : 1.0;
        for (size_t i = 0; i < a.frames(); ++i) {
            const double x = std::max(std::fabs(a.left[i]), std::fabs(a.right[i]));
            env += (x - env) * (x > env ? att : rel);
            if (i % 16 == 0) {
                // -36 dB .. 0 dB of envelope (plus sensitivity) maps onto min .. max
                const double pos = std::clamp((dsp::linToDb(env) + sensDb + 36.0) / 36.0, 0.0, 1.0);
                fl.set(type, minHz * std::pow(maxHz / minHz, pos), q, 0, sr);
                fr.b0 = fl.b0; fr.b1 = fl.b1; fr.b2 = fl.b2; fr.a1 = fl.a1; fr.a2 = fl.a2;
            }
            const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
            a.left[i] = blend(a.left[i], fl.process(a.left[i]) * gainComp, m);
            a.right[i] = blend(a.right[i], fr.process(a.right[i]) * gainComp, m);
        }
        return true;
    }
};

// bitcrush: fewer bits and sample-and-hold downsampling
struct Bitcrush : Effect {
    Envelope bits, downsample, mix;
    Bitcrush(const json &j, const Job &job) {
        label = "bitcrush";
        bits = param(j, "bits", 8, job.tempo);
        downsample = param(j, "downsample", 1, job.tempo);
        mix = param(j, "mix", 1, job.tempo);
        checkKeys(j, {"bits", "downsample", "mix"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        double holdL = 0, holdR = 0, count = 1e9;
        for (size_t i = 0; i < a.frames(); ++i) {
            const double t = i / sr, ds = std::max(1.0, downsample.at(t));
            const double steps = std::pow(2.0, std::clamp(bits.at(t), 1.0, 24.0) - 1);
            if (++count >= ds) { count -= ds; holdL = std::round(a.left[i] * steps) / steps; holdR = std::round(a.right[i] * steps) / steps; }
            const double m = mix.constant() ? mix.at(0) : mix.at(t);
            a.left[i] = blend(a.left[i], holdL, m);
            a.right[i] = blend(a.right[i], holdR, m);
        }
        return true;
    }
};

// vibrato: pitch-only wobble (tape wow, flutter, singer's vibrato), depth in cents
struct Vibrato : Effect {
    Lfo lfo;
    Envelope depth;
    Vibrato(const json &j, const Job &job) {
        label = "vibrato";
        lfo = lfoFrom(j, job, "5.5");
        depth = param(j, "depth", 20, job.tempo);
        checkKeys(j, {"rate", "shape", "phase", "depth"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        // a delay swinging by A samples at f Hz shifts pitch by up to 2*pi*f*A/sr: solve A for the cents wanted. A rate
        // in note values follows the tempo map, so the line is sized for the slowest tempo (the widest swing).
        double slowest = lfo.hz;
        if (lfo.hz <= 0) {
            slowest = 1e9;
            for (auto &p : c.job.tempo.points()) slowest = std::min(slowest, p.bpm / 60.0 / lfo.beats);
        }
        const double maxCents = 100;
        const double maxA = (std::pow(2.0, maxCents / 1200) - 1) * sr / (2 * dsp::kPi * std::max(0.05, slowest));
        dsp::DelayLine L, R;
        L.resize((size_t)(2 * maxA) + 16); R.resize((size_t)(2 * maxA) + 16);
        // the wave is integrated so its derivative (the pitch) follows the LFO shape
        double integ = 0;
        for (size_t i = 0; i < a.frames(); ++i) {
            const double t = i / sr;
            L.push(a.left[i]); R.push(a.right[i]);
            const double cents = std::clamp(depth.at(t), 0.0, maxCents);
            const double beat = lfo.hz > 0 ? 0 : c.job.tempo.secToBeat(t);
            const double f = lfo.hz > 0 ? lfo.hz : c.job.tempo.bpmAtBeat(beat) / 60.0 / lfo.beats;
            const double A = (std::pow(2.0, cents / 1200) - 1) * sr / (2 * dsp::kPi * std::max(0.05, f));
            integ = std::sin(2 * dsp::kPi * (lfo.hz > 0 ? t * lfo.hz : beat / lfo.beats) + lfo.phase * 2 * dsp::kPi);
            const double d = 2 + maxA + A * integ;
            a.left[i] = (float)L.tap(d);
            a.right[i] = (float)R.tap(d);
        }
        return true;
    }
};

// The pitch moved by semis(t) semitones and the time kept (signalsmith-stretch, a phase vocoder), read every 256 samples
// unless `still`; the formants held where they were (keep) and moved by `formant` semitones; crossfaded with the input by
// mix. The output lines up with the input.
void shiftPitch(Audio &a, double sr, const std::function<double(double)> &semis, bool still, double formant, bool keep, const Envelope &mix) {
    const size_t n = a.frames();
    signalsmith::stretch::SignalsmithStretch<float> st;
    st.presetDefault(2, (float)sr);
    st.setFormantSemitones((float)formant, keep);
    if (keep || std::fabs(formant) > 1e-6) {   // the formant envelope is smoothed over the voice's harmonics: tell it where they sit
        const double f0 = medianPitchHz(a, (int)sr);
        if (f0 > 0) st.setFormantBase((float)(f0 / sr));
    }
    st.setTransposeSemitones((float)semis(0));
    // as signalsmith's exact(): seek the first stretch of input so the output starts aligned with it, then feed
    // the rest that far ahead (zeros past the end) while the output is read in step with the timeline
    const int seek = st.outputSeekLength(1.0f);
    std::vector<std::vector<float>> in(2), out(2, std::vector<float>(n, 0.f));
    in[0].assign(a.left.begin(), a.left.end());
    in[1].assign(a.right.begin(), a.right.end());
    for (auto &ch : in) ch.resize(n + seek, 0.f);
    struct At {
        std::vector<std::vector<float>> &v;
        size_t at;
        float *operator[](int ch) { return v[ch].data() + at; }
    };
    st.outputSeek(At{in, 0}, seek);
    const size_t block = still ? 65536 : 256;
    for (size_t pos = 0; pos < n; pos += block) {
        const int b = (int)std::min(block, n - pos);
        if (!still) st.setTransposeSemitones((float)semis(pos / sr));
        st.process(At{in, seek + pos}, b, At{out, pos}, b);
    }
    for (size_t i = 0; i < n; ++i) {
        const double m = mix.constant() ? mix.at(0) : mix.at(i / sr);
        a.left[i] = blend(a.left[i], out[0][i], m);
        a.right[i] = blend(a.right[i], out[1][i], m);
    }
}

// pitch: moves the pitch and keeps the time. "semitones" and "cents" set the shift; the formants move with the pitch
// (Logic's Pitch Shifter) unless "keepFormants" holds them (Logic's Vocal Transformer, where a voice keeps its timbre),
// and "formant" moves them on their own, in semitones.
struct Pitch : Effect {
    Envelope semis, cents, mix;
    double formant = 0;
    bool keep = false;
    Pitch(const json &j, const Job &job) {
        label = "pitch";
        semis = param(j, "semitones", 0, job.tempo);
        cents = param(j, "cents", 0, job.tempo);
        mix = param(j, "mix", 1, job.tempo);
        formant = std::clamp(j.value("formant", 0.0), -24.0, 24.0);
        keep = j.value("keepFormants", false);
        checkKeys(j, {"semitones", "cents", "formant", "keepFormants", "mix"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        auto shift = [&](double t) { return std::clamp(semis.at(t) + cents.at(t) / 100, -48.0, 48.0); };
        const bool still = semis.constant() && cents.constant();
        if (!a.frames() || (still && std::fabs(shift(0)) < 1e-6 && std::fabs(formant) < 1e-6)) return true;   // nothing moves
        if (mix.constant() && mix.at(0) <= 0) return true;
        shiftPitch(a, c.job.sampleRate, shift, still, formant, keep, mix);
        return true;
    }
};

// tune: pitch correction (Logic's and GarageBand's Pitch Correction). The input's fundamental is tracked every 5 ms and
// pulled to the nearest note of "scale" (a key, a list of notes, or every note), unless it sits within "tolerance" cents
// of it; "response" ms is how long the pull takes (0: at once, the robotic step; a few hundred: only long notes settle).
// "detune" cents moves the result; formants stay put; "mix" crossfades. Monophonic: a chord confuses the tracker.
struct Tune : Effect {
    std::set<int> scale;
    double response = 50, tolerance = 10, detune = 0, ref = 440, fmin = 70, fmax = 1000;
    Envelope mix;
    Tune(const json &j, const Job &job, std::string &err) {
        label = "tune";
        if (j.contains("scale") && !parseScale(j["scale"], scale, err)) { err = "tune: " + err; return; }
        response = std::clamp(j.value("response", 50.0), 0.0, 5000.0);
        tolerance = std::clamp(j.value("tolerance", 10.0), 0.0, 100.0);
        detune = std::clamp(j.value("detune", 0.0), -100.0, 100.0);
        ref = std::clamp(j.value("reference", 440.0), 400.0, 480.0);
        if (j.contains("range")) {
            const json &r = j["range"];
            if (!r.is_array() || r.size() != 2 || !r[0].is_number() || !r[1].is_number() || r[0].get<double>() < 30 || r[1].get<double>() <= r[0].get<double>() * 1.5) {
                err = "tune: range is [lowest, highest] fundamental in Hz, the lowest 30 or more"; return;
            }
            fmin = r[0].get<double>(); fmax = std::min(4000.0, r[1].get<double>());
        }
        mix = param(j, "mix", 1, job.tempo);
        checkKeys(j, {"scale", "response", "tolerance", "detune", "reference", "range", "mix"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate, hop = 0.005;
        if (!a.frames() || (mix.constant() && mix.at(0) <= 0)) return true;
        const std::vector<double> f0 = pitchTrack(a, (int)sr, hop, fmin, fmax);
        // the correction in cents per hop: toward the nearest allowed note, eased by the response time
        std::vector<double> corr(f0.size(), 0.0);
        const double ease = response <= 0 ? 1 : 1 - std::exp(-hop * 1000 / response);
        double want = 0, y = 0;
        size_t voiced = 0;
        for (size_t k = 0; k < f0.size(); ++k) {
            if (f0[k] > 0) {
                ++voiced;
                const double m = 69 + 12 * std::log2(f0[k] / ref);
                int target = (int)std::lround(m);
                if (!scale.empty()) {   // the nearest allowed key (ties go down)
                    double best = 1e9;
                    for (int key = (int)std::floor(m) - 7; key <= (int)std::ceil(m) + 7; ++key)
                        if (scale.count((key % 12 + 12) % 12) && std::fabs(m - key) < best - 1e-9) { best = std::fabs(m - key); target = key; }
                }
                const double off = (target - m) * 100;
                want = std::fabs(off) <= tolerance ? 0 : off;
            }   // unvoiced: the last pull holds
            y += (want - y) * ease;
            corr[k] = y + detune;
        }
        if (!voiced) { warnings.push_back("tune: no pitch found in the input (between " + std::to_string((int)fmin) + " and " + std::to_string((int)fmax) + " Hz), nothing corrected"); return true; }
        auto semis = [&](double t) {
            const double x = t / hop;
            const size_t k = std::min(corr.size() - 1, (size_t)x);
            const double fr = std::min(1.0, x - (double)k);
            return (k + 1 < corr.size() ? corr[k] * (1 - fr) + corr[k + 1] * fr : corr[k]) / 100;
        };
        shiftPitch(a, sr, semis, false, 0, true, mix);
        return true;
    }
};

// ringmod: a ring modulator and frequency shifter (Logic's Ringshifter, Pedalboard's Roswell Ringer). "mode": "ring"
// multiplies the input by a sine at "freq" Hz: both sidebands, so a 1 kHz tone at 100 Hz becomes 900 and 1100 Hz (bells,
// robots; a few Hz is a tremolo that flips polarity). "shift" moves every frequency by "freq" Hz (negative: down) and keeps
// one sideband, so harmonics stop being harmonic; a few Hz is a slow phasing. "dual" shifts the left side up and the right
// side down. "delay" (beats, or "delayMs") adds an echo of the effect at "delayLevel"; "feedback" sends the output back
// in (with a delay: a barber-pole spiral, each echo shifted again); "spread" starts the right side's oscillator that far
// into its cycle; "mix" crossfades.
struct Ringmod : Effect {
    Envelope freq, mix;
    int mode = 0;   // 0 ring, 1 shift, 2 dual
    double feedback = 0, delayBeats = 0, delayMs = 0, delayLevel = 1, spread = 0;
    Ringmod(const json &j, const Job &job, std::string &err) {
        label = "ringmod";
        const std::string m = j.value("mode", "ring");
        mode = m == "ring" ? 0 : m == "shift" ? 1 : m == "dual" ? 2 : -1;
        if (mode < 0) { err = "ringmod: mode must be \"ring\", \"shift\" or \"dual\""; return; }
        const std::string scale = j.value("freqScale", "linear");
        if (scale != "linear" && scale != "exp") { err = "ringmod: freqScale must be \"linear\" or \"exp\""; return; }
        freq = param(j, "freq", 100, job.tempo, scale == "exp");   // exp: its curves glide and its LFO swings in octaves
        mix = param(j, "mix", 1, job.tempo);
        feedback = std::clamp(j.value("feedback", 0.0), 0.0, 0.95);
        if (j.contains("delayMs")) delayMs = std::clamp(j["delayMs"].get<double>(), 0.0, 4000.0);
        else if (j.contains("delay")) delayBeats = std::clamp(j["delay"].get<double>(), 0.0, 16.0);   // follows the tempo map
        delayLevel = std::clamp(j.value("delayLevel", 1.0), 0.0, 2.0);
        spread = j.value("spread", 0.0);
        checkKeys(j, {"mode", "freq", "freqScale", "mix", "feedback", "delay", "delayMs", "delayLevel", "spread"}, *this);
    }
    // a 90-degree phase-difference network (two chains of four second-order all-passes, Olli Niemitalo's coefficients):
    // re and im are the analytic signal of the input, 90 degrees apart from about 20 Hz to 20 kHz at 44.1 kHz
    struct Hilbert {
        double st[2][4][4] = {};   // per path and section: x[n-1], x[n-2], y[n-1], y[n-2]
        double late = 0;           // the first path is a sample later
        void process(double x, double &re, double &im) {
            static const double a[2][4] = {{0.6923878, 0.9360654322959, 0.9882295226860, 0.9987488452737},
                                           {0.4021921162426, 0.8561710882420, 0.9722909545651, 0.9952884791278}};
            double out[2];
            for (int p = 0; p < 2; ++p) {
                double v = x;
                for (int k = 0; k < 4; ++k) {
                    double *z = st[p][k];
                    const double y = a[p][k] * a[p][k] * (v + z[3]) - z[1];
                    z[1] = z[0]; z[0] = v; z[3] = z[2]; z[2] = y;
                    v = y;
                }
                out[p] = v;
            }
            re = late; late = out[0];
            im = out[1];
        }
    };
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        const size_t n = a.frames();
        Hilbert hl, hr;
        const bool echo = delayMs > 0 || delayBeats > 0;
        const DelaySpan D = delaySpan(delayBeats, delayMs, c.job, n);
        dsp::DelayLine dl, dr;   // the echo lines on the effect signal
        if (echo) { dl.resize((size_t)D.longest + 4); dr.resize((size_t)D.longest + 4); }
        double phase = 0, outL = 0, outR = 0;   // the effect's last output, fed back
        const double off = 2 * dsp::kPi * spread;
        for (size_t i = 0; i < n; ++i) {
            const double t = i / sr;
            const double inL = a.left[i] + feedback * outL, inR = a.right[i] + feedback * outR;
            double wl, wr;
            if (mode == 0) {
                wl = inL * std::cos(phase);
                wr = inR * std::cos(phase + off);
            } else {
                double reL, imL, reR, imR;
                hl.process(inL, reL, imL);
                hr.process(inR, reR, imR);
                wl = reL * std::cos(phase) + imL * std::sin(phase);   // up by freq
                const double pr = phase + off;
                wr = mode == 1 ? reR * std::cos(pr) + imR * std::sin(pr) : reR * std::cos(pr) - imR * std::sin(pr);
            }
            phase += 2 * dsp::kPi * std::clamp(freq.at(t), -0.45 * sr, 0.45 * sr) / sr;
            if (phase > 2 * dsp::kPi) phase -= 2 * dsp::kPi;
            else if (phase < -2 * dsp::kPi) phase += 2 * dsp::kPi;
            if (echo) {
                const double d = std::max(1.0, std::round(D.at(i))), el = dl.tap(d), er = dr.tap(d);
                dl.push(wl); dr.push(wr);
                wl += delayLevel * el;
                wr += delayLevel * er;
            }
            outL = wl; outR = wr;
            const double m = mix.constant() ? mix.at(0) : mix.at(t);
            a.left[i] = blend(a.left[i], wl, m);
            a.right[i] = blend(a.right[i], wr, m);
        }
        return true;
    }
};

// tape stop / varispeed: plays the incoming audio at "speed" (1 = normal, 0 = stopped), pitch
// and time together. Whenever speed is back at 1 the output is in sync with the input again.
struct TapeStop : Effect {
    Envelope speed;
    TapeStop(const json &j, const Job &job) { label = "tapestop"; speed = param(j, "speed", 1, job.tempo); checkKeys(j, {"speed"}, *this); }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        const std::vector<float> inL = a.left, inR = a.right;
        const size_t n = a.frames();
        double pos = 0;
        bool synced = true;
        for (size_t i = 0; i < n; ++i) {
            const double sp = std::clamp(speed.at(i / sr), 0.0, 4.0);
            if (sp >= 0.9999 && std::fabs(sp - 1) < 1e-4) {
                if (!synced) {   // back in sync: 5 ms fade in from silence avoids a click
                    synced = true;
                }
                pos = (double)i;
                continue;
            }
            synced = false;
            pos += sp;
            const size_t i0 = (size_t)pos;
            const double f = pos - i0;
            float l = 0, r = 0;
            if (i0 + 1 < n) { l = (float)(inL[i0] * (1 - f) + inL[i0 + 1] * f); r = (float)(inR[i0] * (1 - f) + inR[i0 + 1] * f); }
            a.left[i] = l; a.right[i] = r;
        }
        return true;
    }
};

// -------------------------------------------------------------------------------- repeat
// Beat repeat / stutter: at each rising edge of "on" the incoming audio is captured and its first
// "size" beats loop for as long as "on" stays up. A change of "size" while on restarts the loop at the
// new size (1/4 -> 1/8 -> 1/16 -> 1/32 rolls). On a bus it repeats reverb and delay tails too.
struct Repeat : Effect {
    Envelope size, on, mix;
    double fadeMs;
    Repeat(const json &j, const Job &job) {
        label = "repeat";
        size = param(j, "size", 0.25, job.tempo);
        on = param(j, "on", 0, job.tempo);
        mix = param(j, "mix", 1, job.tempo);
        fadeMs = std::clamp(j.value("fade", 2.0), 0.1, 20.0);
        checkKeys(j, {"size", "on", "mix", "fade"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &) override {
        const double sr = c.job.sampleRate;
        const size_t n = a.frames();
        const std::vector<float> inL = a.left, inR = a.right;
        const size_t fadeN = std::max<size_t>(1, (size_t)(fadeMs * 0.001 * sr));
        bool active = false;
        size_t cap = 0, seg = 0, slice = 1;
        double curSize = -1, w = 0;   // w: loop weight, ramps over fadeN at the on/off edges
        size_t repeats = 0;
        auto sliceFrames = [&](size_t at, double beats) {
            const double b = c.job.tempo.secToBeat(at / sr);
            return std::max<size_t>(2 * fadeN + 1, (size_t)std::llround((c.job.tempo.beatToSec(b + beats) - at / sr) * sr));
        };
        for (size_t i = 0; i < n; ++i) {
            const double t = i / sr;
            const bool o = on.at(t) >= 0.5;
            if (o) {
                const double sz = std::clamp(size.at(t), 1.0 / 128, 64.0);
                if (!active) { active = true; cap = seg = i; curSize = sz; slice = sliceFrames(i, sz); ++repeats; }
                else if (std::fabs(sz - curSize) > 1e-9) { seg = i; curSize = sz; slice = sliceFrames(i, sz); }
            } else active = false;
            w = active ? std::min(1.0, w + 1.0 / fadeN) : std::max(0.0, w - 1.0 / fadeN);
            if (w <= 0) continue;
            // position in the loop: the captured audio from `cap`, repeated every `slice` frames since `seg`
            const size_t since = i - seg, pos = since % slice, src = cap + pos;
            double env = 1;
            if (since >= slice && pos < fadeN) env = (double)pos / fadeN;     // each repeat fades in (not the first pass)
            if (slice - pos <= fadeN) env = std::min(env, (double)(slice - pos) / fadeN);   // and out before the next
            const double l = src < n ? inL[src] * env : 0, r = src < n ? inR[src] * env : 0;
            const double m = mix.constant() ? mix.at(0) : mix.at(t);
            const double wl = inL[i] * (1 - w) + l * w, wr = inR[i] * (1 - w) + r * w;
            a.left[i] = blend(inL[i], wl, m);
            a.right[i] = blend(inR[i], wr, m);
        }
        if (!repeats && !on.constant()) warnings.push_back("repeat: \"on\" never reaches 0.5, so nothing repeats");
        return true;
    }
};

// ---------------------------------------------------------------------------- multiband
// Splits the signal into 2-4 bands with Linkwitz-Riley (4th order) crossovers, runs each band
// through its own effect chain, and sums them. Lower bands pass through the all-pass of every
// crossover above them, so an untouched multiband sums back flat (same magnitude, all-pass phase).
// A GarageBand or Logic patch's effect chain (an Audio, Aux or Output patch by name, or any patch folder), played as
// the built-in effects its plug-ins become, in the strip's order
struct PatchChain : Effect {
    std::vector<std::unique_ptr<Effect>> fx;
    PatchChain(const json &j, const Job &job, std::string &err) {
        label = "patch";
        if (!j.contains("patch") || !j["patch"].is_string()) {
            err = "patch: give \"patch\": a GarageBand or Logic patch by name (\"Echo Studio\") or its .patch folder";
            return;
        }
        json chain;
        std::vector<std::string> notes;
        std::string name;
        if (!patchEffectChain(j["patch"].get<std::string>(), job.baseDir, chain, notes, name, err)) return;
        label = "patch '" + name + "'";
        for (auto &n : notes)
            if (std::find(warnings.begin(), warnings.end(), label + ": " + n) == warnings.end()) warnings.push_back(label + ": " + n);
        for (size_t i = 0; i < chain.size(); ++i) {
            auto e = makeEffect(chain[i], job, label + " fx[" + std::to_string(i) + "]", err);
            if (!e) return;
            for (auto &w : e->warnings) warnings.push_back(label + ": " + w);
            e->warnings.clear();
            fx.push_back(std::move(e));
        }
        if (fx.empty()) warnings.push_back(label + ": none of its effects play here, so it passes the sound through");
        checkKeys(j, {"patch"}, *this);
    }
    bool process(Audio &a, const FxContext &c, std::string &err) override {
        for (auto &e : fx) {
            if (!e->process(a, c, err)) { err = label + " " + e->label + ": " + err; return false; }
            for (auto &w : e->warnings)
                if (std::find(warnings.begin(), warnings.end(), label + ": " + w) == warnings.end()) warnings.push_back(label + ": " + w);
            e->warnings.clear();
        }
        return true;
    }
};

struct Multiband : Effect {
    struct Band { double gain = 0; bool solo = false, mute = false; std::vector<std::unique_ptr<Effect>> fx; };
    std::vector<double> xover;
    std::vector<Band> bands;
    double mix;
    Multiband(const json &j, const Job &job, std::string &err) {
        label = "multiband";
        for (auto &f : j.value("crossovers", json::array({250.0, 2500.0}))) xover.push_back(f.get<double>());
        if (xover.empty() || xover.size() > 3) { err = "multiband: \"crossovers\" needs 1 to 3 frequencies"; return; }
        for (size_t i = 1; i < xover.size(); ++i)
            if (xover[i] <= xover[i - 1]) { err = "multiband: crossovers must rise (e.g. [250, 2500])"; return; }
        const json list = j.value("bands", json::array());
        if (!list.empty() && list.size() != xover.size() + 1) {
            err = "multiband: " + std::to_string(xover.size()) + " crossovers make " + std::to_string(xover.size() + 1) +
                  " bands, but \"bands\" has " + std::to_string(list.size());
            return;
        }
        bands.resize(xover.size() + 1);
        for (size_t b = 0; b < list.size(); ++b) {
            const json &bj = list[b];
            bands[b].gain = bj.value("gain", 0.0);
            bands[b].solo = bj.value("solo", false);
            bands[b].mute = bj.value("mute", false);
            const json fxList = bj.value("fx", json::array());
            for (size_t i = 0; i < fxList.size(); ++i) {
                if (fxList[i].is_object() && fxList[i].value("bypass", false)) continue;
                auto fx = makeEffect(fxList[i], job, "band " + std::to_string(b + 1) + " fx[" + std::to_string(i) + "]", err);
                if (!fx) return;
                bands[b].fx.push_back(std::move(fx));
            }
            for (auto &[k, _] : bj.items())
                if (k != "gain" && k != "solo" && k != "mute" && k != "fx")
                    warnings.push_back("multiband band " + std::to_string(b + 1) + ": unknown setting '" + k + "' ignored");
        }
        mix = std::clamp(j.value("mix", 1.0), 0.0, 1.0);
        checkKeys(j, {"crossovers", "bands", "mix"}, *this);
    }
    // one Linkwitz-Riley 4th-order section (two cascaded Butterworth biquads) over a channel
    static void lr4(std::vector<float> &x, Biquad::Type type, double f, double sr) {
        Biquad a, b;
        a.set(type, f, M_SQRT1_2, 0, sr);
        b.set(type, f, M_SQRT1_2, 0, sr);
        for (auto &s : x) s = (float)b.process(a.process(s));
    }
    static void allpass(std::vector<float> &x, double f, double sr) {   // LR4 low + high at f
        std::vector<float> hi = x;
        lr4(x, Biquad::LowPass, f, sr);
        lr4(hi, Biquad::HighPass, f, sr);
        for (size_t i = 0; i < x.size(); ++i) x[i] += hi[i];
    }
    bool process(Audio &a, const FxContext &c, std::string &err) override {
        const double sr = c.job.sampleRate;
        const size_t K = xover.size();
        std::vector<Audio> split(K + 1);
        Audio rest = a;
        for (size_t k = 0; k < K; ++k) {   // peel each band off from the bottom
            split[k] = rest;
            for (auto *ch : {&split[k].left, &split[k].right}) lr4(*ch, Biquad::LowPass, xover[k], sr);
            for (auto *ch : {&rest.left, &rest.right}) lr4(*ch, Biquad::HighPass, xover[k], sr);
            for (size_t j = k + 1; j < K; ++j)   // phase-align with the bands split after it
                for (auto *ch : {&split[k].left, &split[k].right}) allpass(*ch, xover[j], sr);
        }
        split[K] = std::move(rest);
        bool anySolo = false;
        for (auto &b : bands) anySolo |= b.solo;
        Audio out;
        out.resize(a.frames());
        for (size_t b = 0; b < bands.size(); ++b) {
            if (bands[b].mute || (anySolo && !bands[b].solo)) continue;
            for (auto &fx : bands[b].fx) {
                if (!fx->process(split[b], c, err)) { err = "multiband band " + std::to_string(b + 1) + ": " + err; return false; }
                for (auto &w : fx->warnings) warnings.push_back("band " + std::to_string(b + 1) + " " + w);
                fx->warnings.clear();
            }
            const float g = (float)dbToLin(bands[b].gain);
            for (size_t i = 0; i < out.frames() && i < split[b].frames(); ++i) {
                out.left[i] += split[b].left[i] * g;
                out.right[i] += split[b].right[i] * g;
            }
        }
        for (size_t i = 0; i < a.frames(); ++i) {
            a.left[i] = blend(a.left[i], out.left[i], mix);
            a.right[i] = blend(a.right[i], out.right[i], mix);
        }
        return true;
    }
};

// ---------------------------------------------------------------------------- level match
// "match" on any effect: run it, then bring its output back to the input's loudness. "follow" (true)
// tracks the level over time: input and output K-weighted power envelopes, smoothed forward and backward (zero
// phase, ~matchMs wide), set the gain, so automated drive, a resonator's boost or a comb freeze change
// the tone and not the balance, without pumping on transients. Where the input is near silence (45 dB
// under its loud parts) the gain holds, so tails an effect adds (resonator ring, a delay's last repeats)
// are not pulled down. "static": one gain for the whole timeline (overall K-weighted power).
struct Matched : Effect {
    std::unique_ptr<Effect> inner;
    bool follow;
    double ms;
    Matched(std::unique_ptr<Effect> fx, bool followLevel, double matchMs) : inner(std::move(fx)), follow(followLevel), ms(matchMs) {
        label = inner->label;
        warnings = std::move(inner->warnings);
        lateCurves = std::move(inner->lateCurves);
        inner->warnings.clear();
        inner->lateCurves.clear();
        automated = inner->automated;
        curves = inner->curves;
    }
    bool process(Audio &a, const FxContext &c, std::string &err) override {
        const size_t n = a.frames();
        std::vector<float> pin = kWeightedPower(a, c.job.sampleRate);   // loudness, not raw power: a resonance
        if (!inner->process(a, c, err)) return false;                     // moves energy up where ears weigh it more
        label = inner->label;
        latencySamples = inner->latencySamples;
        curves = inner->curves;   // a plugin adds its curves while it runs
        for (auto &w : inner->warnings) warnings.push_back(w);
        inner->warnings.clear();
        if (!n) return true;
        std::vector<float> pout = kWeightedPower(a, c.job.sampleRate);
        if (!follow) {
            double inPow = 0, outPow = 0;
            for (size_t i = 0; i < n; ++i) { inPow += pin[i]; outPow += pout[i]; }
            if (outPow > 1e-12 && inPow > 1e-12) {
                const float g = (float)std::sqrt(inPow / outPow);
                for (size_t i = 0; i < n; ++i) { a.left[i] *= g; a.right[i] *= g; }
            }
            return true;
        }
        const double sr = c.job.sampleRate;
        const double coef = std::exp(-1.0 / (ms * 0.0005 * sr));   // two passes of half the window
        auto smooth = [&](std::vector<float> &v) {
            double e = v[0];
            for (size_t i = 0; i < n; ++i) { e = v[i] + (e - v[i]) * coef; v[i] = (float)e; }
            e = v[n - 1];
            for (size_t i = n; i-- > 0;) { e = v[i] + (e - v[i]) * coef; v[i] = (float)e; }
        };
        smooth(pin); smooth(pout);
        // the input's loud level: 95th percentile of the smoothed power (sampled)
        std::vector<float> sample;
        for (size_t i = 0; i < n; i += 64) sample.push_back(pin[i]);
        std::nth_element(sample.begin(), sample.begin() + (long)(sample.size() * 95 / 100), sample.end());
        const double loud = sample[sample.size() * 95 / 100];
        const double gate = std::max(1e-10, loud * dbToLin(-90));   // power: 45 dB under the loud parts
        const double floor = 1e-10, gMax = dbToLin(12), gMin = dbToLin(-40);
        // gain where the input sounds; held (forward, and backward before the first sound) where it doesn't
        std::vector<float> gain(n, -1.f);
        long first = -1;
        for (size_t i = 0; i < n; ++i)
            if (pin[i] >= gate) {
                gain[i] = (float)std::clamp(std::sqrt((pin[i] + floor) / (pout[i] + floor)), gMin, gMax);
                if (first < 0) first = (long)i;
            }
        if (first < 0) return true;   // silent input: nothing to match
        float held = gain[(size_t)first];
        for (size_t i = 0; i < n; ++i) {
            if (gain[i] < 0) gain[i] = held;
            else held = gain[i];
            a.left[i] *= gain[i]; a.right[i] *= gain[i];
        }
        return true;
    }
};

} // namespace

double truePeakDb(const Audio &a) {
    double pk = 0;
    for (size_t i = 0; i < a.frames(); ++i) {
        pk = std::max({pk, (double)std::fabs(a.left[i]), (double)std::fabs(a.right[i])});
        if (std::max(std::fabs(a.left[i]), std::fabs(a.right[i])) > pk * 0.5)
            pk = std::max({pk, interPeak(a.left, i), interPeak(a.right, i)});
    }
    return dsp::linToDb(pk);
}

std::vector<std::string> builtinEffectTypes() {
    return {"gain", "eq", "filter", "delay", "reverb", "convolve", "compressor", "limiter", "saturate", "clip", "chorus", "width", "duck",
            "tremolo", "pan", "gate", "phaser", "amp", "rotary", "autowah", "bitcrush", "vibrato", "pitch", "tune", "ringmod", "tapestop", "repeat", "multiband", "patch"};
}

std::unique_ptr<Effect> makeEffect(const json &j, const Job &job, const std::string &context, std::string &err) {
    std::unique_ptr<Effect> fx;
    try {
        if (!j.is_object()) { err = context + ": each effect must be an object"; return nullptr; }
        if (j.contains("plugin")) fx = std::make_unique<PluginFx>(j, job, err);
        else {
            const std::string t = j.value("type", "");
            if (t == "gain") fx = std::make_unique<Gain>(j, job);
            else if (t == "eq") fx = std::make_unique<Eq>(j, job, err);
            else if (t == "filter") fx = std::make_unique<Filter>(j, job, err);
            else if (t == "delay") fx = std::make_unique<Delay>(j, job, err);
            else if (t == "reverb") fx = std::make_unique<Reverb>(j, job);
            else if (t == "convolve") fx = std::make_unique<Convolve>(j, job, err);
            else if (t == "compressor") fx = std::make_unique<Compressor>(j, job);
            else if (t == "limiter") fx = std::make_unique<Limiter>(j, job);
            else if (t == "saturate") fx = std::make_unique<Saturate>(j, job);
            else if (t == "clip") fx = std::make_unique<Clip>(j, job);
            else if (t == "chorus") fx = std::make_unique<Chorus>(j, job);
            else if (t == "width") fx = std::make_unique<Width>(j, job);
            else if (t == "duck") fx = std::make_unique<Duck>(j, job, err);
            else if (t == "tremolo") fx = std::make_unique<Tremolo>(j, job);
            else if (t == "pan") fx = std::make_unique<Pan>(j, job);
            else if (t == "gate") fx = std::make_unique<Gate>(j, job, err);
            else if (t == "phaser") fx = std::make_unique<Phaser>(j, job);
            else if (t == "amp") fx = std::make_unique<Amp>(j, job);
            else if (t == "rotary") fx = std::make_unique<Rotary>(j, job);
            else if (t == "autowah") fx = std::make_unique<AutoWah>(j, job, err);
            else if (t == "bitcrush") fx = std::make_unique<Bitcrush>(j, job);
            else if (t == "vibrato") fx = std::make_unique<Vibrato>(j, job);
            else if (t == "pitch") fx = std::make_unique<Pitch>(j, job);
            else if (t == "tune") fx = std::make_unique<Tune>(j, job, err);
            else if (t == "ringmod") fx = std::make_unique<Ringmod>(j, job, err);
            else if (t == "tapestop") fx = std::make_unique<TapeStop>(j, job);
            else if (t == "repeat") fx = std::make_unique<Repeat>(j, job);
            else if (t == "multiband") fx = std::make_unique<Multiband>(j, job, err);
            else if (t == "patch") fx = std::make_unique<PatchChain>(j, job, err);
            else {
                std::string list;
                for (auto &n : builtinEffectTypes()) list += (list.empty() ? "" : ", ") + n;
                err = context + ": unknown effect type '" + t + "' (built-in: " + list + "; or {\"plugin\": \"<clap id>\"})";
                return nullptr;
            }
        }
    } catch (const std::exception &e) {
        err = context + ": " + e.what();
        return nullptr;
    }
    if (!err.empty()) { err = context + ": " + err; return nullptr; }
    if (j.contains("intended")) {
        if (j["intended"].is_boolean()) fx->intended = j["intended"].get<bool>();
        else fx->warnings.push_back(fx->label + ": \"intended\" must be true or false; ignored");
    }
    fx->automated = (j.contains("automate") && j["automate"].is_object() && !j["automate"].empty()) ||
                    (j.contains("lfo") && j["lfo"].is_object() && !j["lfo"].empty());
    if (auto *eq = dynamic_cast<Eq *>(fx.get()); eq && !eq->bandCurves.empty()) {   // curves on its bands
        fx->automated = true;
        fx->curves.insert(fx->curves.end(), eq->bandCurves.begin(), eq->bandCurves.end());
    }
    if (fx->automated && !j.contains("plugin")) {   // built-in settings: the same curves the effect runs (plugin effects add theirs in process)
        std::set<std::string> keys;
        for (const char *k : {"automate", "lfo"})
            if (j.contains(k) && j[k].is_object()) for (auto &[name, _] : j[k].items()) keys.insert(name);
        for (const auto &k : keys) {
            try { fx->curves.push_back({k, param(j, k.c_str(), 0.0, job.tempo)}); } catch (const std::exception &) {}
        }
    }
    if (j.contains("automate") && j["automate"].is_object())
        for (auto &[k, v] : j["automate"].items()) {
            double fb, fv;
            if (j.contains(k) && j[k].is_number() && firstPoint(v, fb, fv) && fb > 0 && std::fabs(fv - j[k].get<double>()) > 1e-9)
                fx->lateCurves.push_back({fb, fx->label + ": " + lateCurveWarning("'" + k + "'", fb, fv, j[k].get<double>())});
        }
    if (j.contains("match")) {   // level match, for any effect
        const json &m = j["match"];
        int mode = -1;   // 0 off, 1 follow, 2 static
        if (m.is_boolean()) mode = m.get<bool>() ? 1 : 0;
        else if (m.is_string() && m == "follow") mode = 1;
        else if (m.is_string() && m == "static") mode = 2;
        if (mode < 0) fx->warnings.push_back(fx->label + ": match must be true, false, \"follow\" or \"static\"; ignored");
        else if (mode > 0) {
            const double ms = std::clamp(j.contains("matchMs") && j["matchMs"].is_number() ? j["matchMs"].get<double>() : 300.0, 20.0, 5000.0);
            fx = std::make_unique<Matched>(std::move(fx), mode == 1, ms);
        }
    }
    return fx;
}

} // namespace wl
