#pragma once
// Running plugins (CLAP or VST3) over a whole timeline: instruments (notes in, audio out) and
// effects (audio in, audio out), with parameter automation.
#include "automation.hpp"
#include "plugin.hpp"
#include "state_file.hpp"
#include "job.hpp"
#include "wav.hpp"

#include <memory>
#include <string>
#include <vector>

namespace wl {

struct PluginSetup {
    std::string spec, stateFile, stateFormat, preset;
    std::vector<ParamSetting> params;                         // set once
    std::vector<std::pair<std::string, Envelope>> automation; // name → curve
    bool verbose = false;
    double warmup = -1;
    int realtime = -1;   // 1 on, 0 off, -1 = on for plugins known to need it
};

struct OpenedPlugin {
    std::unique_ptr<Plugin> plugin;
    std::string id, name, format, stateFormat, preset;
    std::vector<ParamValue> initial;
    std::vector<AutoParam> autos;
    std::vector<std::string> warnings;
};

// Load a state file into a plugin, running the file's transform on the plugin's current state
// first when the format needs it (e.g. a DX7 voice patched into Dexed's state).
bool loadStateInto(Plugin &plugin, StateFile &sf, std::string &err);

// A preset by name: the plugin's own library (CLAP preset discovery, VST3 program list), then
// preset files for it (preset folders, DX7 cartridges, NKS).
bool loadPresetByName(Plugin &plugin, const PluginInfo &info, const std::string &query, std::string &loadedName,
                      std::string &stateFormat, std::string &err, std::vector<std::string> *warnings = nullptr);

// The setup of a plugin effect from its entry in an "fx" chain ({"plugin", "state", "preset", "params",
// "automate", "warmup"}), as renders open it. Defined in effects.cpp.
PluginSetup pluginEffectSetup(const nlohmann::json &fx, const Job &job);

// Resolve, create, load state, resolve and apply parameters. `context` prefixes errors.
bool openPlugin(const PluginSetup &setup, const std::string &context, OpenedPlugin &out, std::string &err);

// Note events for a track, sorted, note-offs first on ties. A note that starts while its key is still held releases
// the earlier one there, so no note-off ends a later note.
std::vector<TimedEvent> scheduleNotes(const std::vector<Note> &notes, int sampleRate);
// Adds the track's MIDI CC / pitch bend / pressure automation as events (sampled every 64
// frames, only when the quantized value changes) and re-sorts.
void scheduleControllers(const Track &track, int sampleRate, double seconds, std::vector<TimedEvent> &events);

// Activate, render out.frames() frames (with a discarded pre-roll), deactivate.
// `input` (optional) feeds the plugin's first audio input port.
bool runPlugin(const Job &job, OpenedPlugin &p, const std::vector<TimedEvent> &events, const Audio *input, Audio &out,
               std::string &err);

// Mutes non-finite samples and anything above +30 dBFS (no real signal gets there) and warns
// with the count, the worst level and the first time. Runs on every plugin's output, every
// built-in instrument and after every effect.
void muteGarbage(Audio &out, int sampleRate, const std::string &name, std::vector<std::string> &warnings);

// 1 when only the left channel sounds and the right is digital silence for the whole buffer, 2 for the
// reverse, 0 otherwise. fillSilentChannel copies the sounding side across and warns: runPlugin does it
// for every instrument (some write a mono voice into one side of a stereo output).
int oneSidedChannel(const Audio &out);
bool fillSilentChannel(Audio &out, const std::string &name, std::vector<std::string> &warnings);

} // namespace wl
