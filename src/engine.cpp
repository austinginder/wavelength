#include "engine.hpp"

#include "catalog.hpp"
#include "platform.hpp"
#include "preset_files.hpp"
#include "state_file.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <map>

namespace wl {

bool loadStateInto(Plugin &plugin, StateFile &sf, std::string &err) {
    if (sf.state.empty() && !sf.fxParams.empty() && std::string(plugin.format()) != "vst2") {
        err = "a VST2 parameter-list preset (" + sf.fxKind + ") only loads into a VST2 plugin; set the values with \"params\" instead";
        return false;
    }
    if (sf.transform) {
        std::vector<uint8_t> current;
        if (!plugin.getState(current, err) || !sf.transform(plugin, current, sf.state, err)) return false;
        sf.transform = nullptr;
        if (sf.state.empty()) return true;   // the transform set parameters only (a Microtonic drum)
    }
    if (!plugin.loadState(sf, err)) return false;
    return !sf.after || sf.after(plugin, err);
}

bool loadPresetByName(Plugin &plugin, const PluginInfo &info, const std::string &query, std::string &loadedName,
                      std::string &stateFormat, std::string &err, std::vector<std::string> *warnings) {
    std::string pluginErr, q = query, suffix;
    const size_t hash = query.rfind('#');   // "AC BD Back#3": a Microtonic drum on channel 3
    if (hash != std::string::npos && hash + 1 < query.size() && std::isdigit((unsigned char)query[hash + 1])) {
        q = query.substr(0, hash);
        suffix = query.substr(hash);
    }
    const auto lower = [](std::string s) { std::transform(s.begin(), s.end(), s.begin(), ::tolower); return s; };
    PresetInfo hit;
    std::vector<PresetInfo> files;
    if (plugin.loadPreset(query, loadedName, pluginErr)) {
        if (lower(loadedName) == lower(query)) return true;
        // the plugin's library matched only part of the name: a preset file with exactly that name wins
        // ("Sawyer Bass" is a program in an OB-Xd bank, not the factory "Rush Sawyer Bass OB-Xd")
        files = filePresets(info);
        const auto exact = std::find_if(files.begin(), files.end(), [&](const PresetInfo &p) { return lower(p.name) == lower(q); });
        if (exact == files.end()) return true;
        hit = *exact;
    } else {
        // not in the plugin's own library: a preset file in its preset folders, a cartridge voice, NKS
        files = filePresets(info);
        std::string fileErr;
        // a factory preset the plugin lists but will not select ("Basses / Attacky" in Surge 1.x's Audio
        // Unit) is often also a patch file ("Basses/Attacky")
        std::string fq = q;
        if (pluginErr.find(" did not load preset") != std::string::npos)
            for (size_t i; (i = fq.find(" / ")) != std::string::npos;) fq.replace(i, 3, "/");
        if (!findPreset(files, fq, hit, fileErr)) {   // maybe new NKS files: rebuild that index once
            nksPresets(info, true);
            files = filePresets(info);
            if (files.empty() || !findPreset(files, fq, hit, fileErr)) {
                // the plugin's own library had the name but would not load it: that is the error that matters
                const bool known = pluginErr.find(" did not load preset") != std::string::npos;
                err = files.empty() || known ? pluginErr : fileErr;
                return false;
            }
        }
    }
    if (!suffix.empty()) hit.location += suffix;
    StateFile sf;
    if (!readStateFile(hit.location, "auto", sf, err) || !loadStateInto(plugin, sf, err)) return false;
    if (warnings) for (auto &w : sf.warnings) warnings->push_back("preset '" + hit.name + "': " + w);
    loadedName = hit.name;
    stateFormat = sf.format;
    return true;
}

bool openPlugin(const PluginSetup &setup, const std::string &context, OpenedPlugin &out, std::string &err) {
    PluginInfo info;
    if (!resolvePlugin(setup.spec, info, err)) { err = context + ": " + err; return false; }
    if (!info.arch.empty() && info.arch != platform::hostArch()) {
        err = context + ": " + info.name + " is " + info.arch + "-only, so it runs in a worker process under Rosetta: use it on a track "
              "(not with --jobs 0, and not as a bus or master effect yet)";
        return false;
    }
    out.id = info.id;
    out.name = info.name;
    out.format = info.format;
    out.plugin = createPlugin(info, err);
    if (!out.plugin) { err = context + ": " + err; return false; }
    out.plugin->verbose = setup.verbose;
    out.plugin->warmup = setup.warmup;
    std::string n;
    for (unsigned char c : info.name) if (std::isalnum(c)) n += (char)std::tolower(c);
    // plugins known to start their voices from a main-thread timer: silent unless paced to the clock
    out.plugin->realtime = setup.realtime >= 0 ? setup.realtime == 1 : n == "roboto";
    if (setup.warmup < 0) {   // plugins known to load patches or samples asynchronously after activation
        if (n == "voltagemodular") out.plugin->warmup = 5;
        else if (n == "bbcsymphonyorchestra") out.plugin->warmup = 6;
        else if (n == "analoglabv") out.plugin->warmup = 15;   // sampled engines stream after activation
        else if (n == "decentsampler") out.plugin->warmup = 3;
    }

    // a preset or state the plugin silently ignores leaves every parameter where it was
    auto snapshot = [&] {
        std::vector<double> v;
        for (const auto &p : out.plugin->params()) v.push_back(p.value);
        return v;
    };
    auto checkChanged = [&](const std::vector<double> &before, const std::string &what) {
        // plugins whose state selects a program without moving any parameter (AAS Player, DecentSampler,
        // SynthMaster, BBC Symphony Orchestra's NKS instruments) would always trip this check
        if (out.stateFormat == "aas" || out.stateFormat == "decentsampler" || info.name.rfind("SynthMaster", 0) == 0 ||
            info.name == "BBC Symphony Orchestra") return;
        const auto after = snapshot();
        if (before.empty() || before.size() != after.size()) return;
        for (size_t i = 0; i < before.size(); ++i) if (std::fabs(before[i] - after[i]) > 1e-7) return;
        out.warnings.push_back(what + " changed none of " + info.name + "'s " + std::to_string(before.size()) +
                               " parameters: it was either already loaded or ignored (wrong format for this plugin?)");
    };
    if (!setup.preset.empty()) {
        const auto before = snapshot();
        if (!loadPresetByName(*out.plugin, info, setup.preset, out.preset, out.stateFormat, err, &out.warnings)) { err = context + ": " + err; return false; }
        out.plugin->pump(100);
        checkChanged(before, "preset '" + out.preset + "'");
    }
    if (!setup.stateFile.empty()) {
        StateFile sf;
        if (!readStateFile(setup.stateFile, setup.stateFormat, sf, err)) { err = context + ": " + err; return false; }
        out.stateFormat = sf.format;
        const auto before = snapshot();
        if (!loadStateInto(*out.plugin, sf, err)) { err = context + ": " + err; return false; }
        for (auto &w : sf.warnings) out.warnings.push_back(w);
        out.plugin->pump(50);
        checkChanged(before, "state " + sf.format + " file");
    }
    auto lookup = [&](const std::string &key, ParamInfo &pi) -> bool {
        if (out.plugin->findParam(key, pi)) return true;
        err = context + ": no parameter '" + key + "' on " + info.name + " (run `wavelength params \"" + info.name + "\"`)";
        return false;
    };
    for (auto p : setup.params) {
        ParamInfo pi;
        if (!lookup(p.key, pi)) return false;
        if (!p.text.empty() && !out.plugin->valueFromText(pi.id, p.text, p.value)) {
            err = context + ": " + info.name + " could not read '" + p.text + "' as a value of '" + pi.name + "' (now showing '" +
                  pi.display + "'); use a number in [" + std::to_string(pi.min) + " .. " + std::to_string(pi.max) + "] or its own text format";
            return false;
        }
        const double lo = std::min(pi.min, pi.max), hi = std::max(pi.min, pi.max);
        const double v = std::clamp(p.value, lo, hi);
        if (std::fabs(v - p.value) > 1e-6 * std::max(1.0, hi - lo)) {
            char buf[160];
            std::snprintf(buf, sizeof buf, "parameter '%s' = %g is outside [%g .. %g]; clamped to %g", pi.name.c_str(), p.value, lo, hi, v);
            out.warnings.push_back(buf);
        }
        out.initial.push_back({pi.id, pi.cookie, v});
    }
    for (const auto &[key, env] : setup.automation) {
        ParamInfo pi;
        if (!lookup(key, pi)) return false;
        Envelope e = env.normalized() ? env.scaled(pi.min, pi.max) : env;
        if (e.needsText()) {   // display text and note names in the curve, read by the plugin once per distinct text
            std::map<std::string, double> cache;
            auto read = [&](const std::string &text, double &plain) {
                auto it = cache.find(text);
                if (it != cache.end()) { plain = it->second; return true; }
                double hz;
                bool ok = false;
                if (Envelope::noteHz(text, hz)) {   // a note name: its frequency, in the forms plugins usually read
                    char buf[3][40];
                    std::snprintf(buf[0], sizeof buf[0], "%.2f Hz", hz);
                    std::snprintf(buf[1], sizeof buf[1], "%.2f", hz);
                    std::snprintf(buf[2], sizeof buf[2], "%.4f kHz", hz / 1000);
                    for (auto *t : buf) if (!ok) ok = out.plugin->valueFromText(pi.id, t, plain);
                } else ok = out.plugin->valueFromText(pi.id, text, plain);
                if (ok) cache[text] = plain;
                return ok;
            };
            std::string bad;
            if (!e.resolveText(read, bad)) {
                err = context + ": " + info.name + " could not read '" + bad + "' in the '" + pi.name + "' curve as a value (now showing '" +
                      pi.display + "'); use its own text format, a note name for a frequency, or a plain number in [" +
                      std::to_string(pi.min) + " .. " + std::to_string(pi.max) + "]";
                return false;
            }
        }
        out.autos.push_back({pi.id, pi.cookie, pi.name, e});
        out.initial.push_back({pi.id, pi.cookie, std::clamp(e.at(0), std::min(pi.min, pi.max), std::max(pi.min, pi.max))});
    }
    if (!out.plugin->setParams(out.initial, err)) { err = context + ": " + err; return false; }
    return true;
}

std::vector<TimedEvent> scheduleNotes(const std::vector<Note> &notes, int sampleRate) {
    // Plugins match a note-off to its key, not to one note: when a note starts while an earlier one on its key still
    // sounds (a chord tone held over the bar line by 0.05 beats), the earlier note's off would end the new one. So the
    // earlier note is released right where the new one starts, and the key's last off comes when the last of them ends.
    struct Span { int64_t on, off; double velocity; };
    std::map<std::pair<int, int>, std::vector<Span>> keys;
    for (const auto &n : notes) {
        const int64_t on = (int64_t)std::llround(n.start * sampleRate);
        keys[{n.channel, n.key}].push_back({on, std::max(on + 1, (int64_t)std::llround((n.start + n.length) * sampleRate)), n.velocity});
    }
    std::vector<TimedEvent> events;
    for (auto &[id, spans] : keys) {
        const auto [channel, key] = id;
        std::stable_sort(spans.begin(), spans.end(), [](const Span &a, const Span &b) { return a.on < b.on; });
        for (size_t i = 0; i < spans.size();) {
            size_t e = i;   // notes that start together (a doubled note) sound together
            int64_t off = 0;
            for (; e < spans.size() && spans[e].on == spans[i].on; ++e) {
                events.push_back({spans[e].on, true, key, channel, spans[e].velocity});
                off = std::max(off, spans[e].off);
            }
            const bool again = e < spans.size() && spans[e].on < off;
            for (size_t x = i; x < e; ++x) events.push_back({again ? spans[e].on : off, false, key, channel, spans[x].velocity});
            if (again) spans[e].off = std::max(spans[e].off, off);   // a long note goes on past a short one inside it
            i = e;
        }
    }
    std::stable_sort(events.begin(), events.end(), [](const TimedEvent &a, const TimedEvent &b) {
        return a.frame != b.frame ? a.frame < b.frame : (!a.on && b.on);
    });
    return events;
}

void scheduleControllers(const Track &track, int sampleRate, double seconds, std::vector<TimedEvent> &events) {
    const int64_t total = (int64_t)std::ceil(seconds * sampleRate);
    auto add = [&](const Envelope &env, TimedEvent::Kind kind, int number, double steps, auto toValue) {
        if (env.empty()) return;
        double last = NAN;
        for (int64_t f = 0; f < total; f += 64) {
            const double v = std::round(toValue(env.at((double)f / sampleRate)) * steps) / steps;
            if (v == last) continue;
            last = v;
            TimedEvent e{f, false, -1, 0, 0};
            e.kind = kind; e.number = number; e.value = v; e.range = track.bendRange;
            events.push_back(e);
        }
    };
    for (const auto &[num, env] : track.ccAutomation) add(env, TimedEvent::CC, num, 127, [](double v) { return std::clamp(v / 127.0, 0.0, 1.0); });
    add(track.pressureAutomation, TimedEvent::Pressure, 0, 127, [](double v) { return std::clamp(v / 127.0, 0.0, 1.0); });
    const double range = std::max(0.01, track.bendRange);
    add(track.bendAutomation, TimedEvent::PitchBend, 0, 8192, [range](double semis) { return std::clamp(semis / range, -1.0, 1.0); });
    // controllers before notes at the same frame, so a note starts already bent
    std::stable_sort(events.begin(), events.end(), [](const TimedEvent &a, const TimedEvent &b) {
        if (a.frame != b.frame) return a.frame < b.frame;
        const int ra = a.kind != TimedEvent::Note ? 0 : a.on ? 2 : 1, rb = b.kind != TimedEvent::Note ? 0 : b.on ? 2 : 1;
        return ra < rb;
    });
}

// Plugins occasionally emit a lone sample of garbage (DUNE 3 once wrote 9188.0, +79 dBFS, into a brass
// chord): it clicks, excites every reverb downstream, pumps the limiter and wrecks the track's loudness
// reading. Mute non-finite samples and anything above +30 dBFS, which no real signal reaches, and say where.
void muteGarbage(Audio &out, int sampleRate, const std::string &name, std::vector<std::string> &warnings) {
    constexpr float kMax = 31.6f;   // +30 dBFS
    size_t count = 0, first = 0;
    float worst = 0;
    bool nonFinite = false;
    for (size_t i = 0; i < out.frames(); ++i)
        for (float *s : {&out.left[i], &out.right[i]}) {
            const bool bad = !std::isfinite(*s);
            if (!bad && std::fabs(*s) <= kMax) continue;
            if (!count) first = i;
            ++count;
            if (bad) nonFinite = true;
            else worst = std::max(worst, std::fabs(*s));
            *s = 0;
        }
    if (!count) return;
    const double t = (double)first / sampleRate;
    char at[32];
    std::snprintf(at, sizeof at, "%d:%04.1f", (int)(t / 60), std::fmod(t, 60.0));
    std::string what = std::to_string(count) + (count == 1 ? " sample" : " samples");
    what += nonFinite ? " that were not numbers (NaN or infinity)" : "";
    if (worst > 0) what += (nonFinite ? " or" : "") + std::string(" up to ") + std::to_string((int)std::lround(20 * std::log10(worst))) + " dBFS";
    warnings.push_back(name + " output " + what + ", first at " + at + " (render time, before any lead-in); they were muted");
}

// FigBug's RP2A03 and SID write their mono chip into channel 0 of a stereo output and leave channel 1
// empty: the part plays hard left. No stereo instrument leaves one side at digital silence for a whole
// render while the other sounds, so copy the sounding side across and say so.
int oneSidedChannel(const Audio &out) {
    constexpr float kSilent = 1e-7f, kSound = 1e-4f;   // -140 dBFS, -80 dBFS
    float peakL = 0, peakR = 0;
    for (size_t i = 0; i < out.frames(); ++i) {
        peakL = std::max(peakL, std::fabs(out.left[i]));
        peakR = std::max(peakR, std::fabs(out.right[i]));
    }
    if (peakR <= kSilent && peakL >= kSound) return 1;
    if (peakL <= kSilent && peakR >= kSound) return 2;
    return 0;
}

bool fillSilentChannel(Audio &out, const std::string &name, std::vector<std::string> &warnings) {
    const int side = oneSidedChannel(out);
    if (!side) return false;
    if (side == 1) out.right = out.left;
    else out.left = out.right;
    warnings.push_back(name + " sounds only in the " + (side == 1 ? "left" : "right") +
                       " channel of its stereo output (a mono instrument written into one side): copied to the " +
                       (side == 1 ? "right" : "left") + " so the part plays in the centre");
    return true;
}

bool runPlugin(const Job &job, OpenedPlugin &p, const std::vector<TimedEvent> &events, const Audio *input, Audio &out,
               std::string &err) {
    if (!p.plugin->render(job, events, p.initial, p.autos, input, out, p.warnings, err)) return false;
    muteGarbage(out, job.sampleRate, p.name, p.warnings);
    if (!input) fillSilentChannel(out, p.name, p.warnings);
    return true;
}

} // namespace wl
