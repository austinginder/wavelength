#pragma once
// A render job: the JSON document agents write. See docs/job-format.md.
#include "automation.hpp"
#include "encode.hpp"
#include "meter.hpp"
#include "tempo.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <utility>
#include <vector>

namespace wl {

struct Note {
    double start, length;   // seconds
    int key, channel;
    double velocity;        // 0..1
    std::vector<std::pair<double, double>> bend;   // (seconds after the note start, semitones); empty = none
    std::vector<std::pair<double, double>> dyn;    // (seconds after the note start, 0..1): shapes the velocityTo controller
};

struct ParamSetting {
    std::string key;        // "#id", "Name" or "Module/Name"
    double value;           // plain value in the parameter's own range
    std::string text;       // or the plugin's display text ("800 Hz"), parsed by the plugin
};

struct Track {
    std::string name, plugin;
    std::string stateFile, stateFormat, preset;
    std::vector<ParamSetting> params;
    std::vector<Note> notes;
    double gainDb = 0, pan = 0;
    double warmup = -1;                                          // seconds; < 0 = job warmup
    int realtime = -1;                                           // "realtime": 1 on, 0 off, -1 = known plugins only
    bool mute = false;
    double firstSoundBeat = 1e18;   // earliest note or clip (beats); late automation before it is inaudible
    bool harmony = true;            // "harmony": false = unpitched material: lint leaves it out of chords and voices
    bool stem = true;               // write this track's stem file (render --tracks turns it off for helper tracks)
    int stemNumber = -1;            // the "NN-" of its stem file (render --tracks keeps the full job's numbers); -1 = its position
    nlohmann::json fx = nlohmann::json::array();               // effect chain, in order
    std::vector<std::pair<std::string, double>> sends;          // bus name → dB (post-fader)
    GainCurve gainAutomation;                                    // fader dB over time plus rides (empty = none)
    Envelope panAutomation;                                      // pan -1..1 over time (empty = static pan)
    bool balancePan = false;                                     // "panLaw": "balance": the near side stays, the far side falls as (1 - |pan|)^2
    std::vector<std::pair<int, Envelope>> ccAutomation;          // MIDI CC number → value 0..127 over time
    Envelope bendAutomation;                                     // pitch bend in semitones over time
    Envelope pressureAutomation;                                 // channel pressure 0..127 over time
    double bendRange = 2;                                        // the plugin's pitch-bend range, semitones
    std::vector<std::pair<std::string, Envelope>> paramAutomation;   // plugin parameter curves
    nlohmann::json sampler;                                      // builtin:sampler settings
    nlohmann::json shepard;                                      // builtin:shepard settings
    int drumKey = 0;                                             // builtin:drums "drum": every note plays this GM key
    nlohmann::json synth;                                        // builtin:synth patch settings (merged over "preset")
    nlohmann::json clips = nlohmann::json::array();              // builtin:audio clips
    std::string output;                                          // bus to feed instead of the master ("" = master)
    std::vector<std::pair<std::string, Envelope>> sendAutomation;   // bus name → send dB over time
    std::vector<std::string> warnings;                           // found while parsing (range, articulations)
    nlohmann::json source;                                       // the track as parsed (after note edits): the render cache's key
};

struct Bus {
    std::string name;
    double gainDb = 0;
    double pan = 0;                 // -1..1 after its fader; balancePan: GarageBand's and Logic's law (see Track)
    bool balancePan = false;
    nlohmann::json fx = nlohmann::json::array();
    std::string output;             // another bus to feed ("" = master)
    bool stem = false;              // "stem": true writes the bus (after its fx, before its fader) to stems/bus-<name>.wav
    GainCurve gainAutomation;       // dB added to the bus gain over time (automation.gain + rides)
    double firstSoundBeat = 1e18;   // earliest note of a track feeding it (directly, by send or through buses)
    std::vector<std::string> warnings;   // found while parsing (late gain curves)
};

struct Marker {
    double beat, sec;
    std::string name;
    bool checks = true;   // "checks": false = this section is meant as it is (a false-ending silence, a soft peak): no arrangement warnings
};

// render --from/--to: a stretch of the song rendered on its own (with pre-roll that is cut again)
struct RenderWindow {
    bool on = false;
    double fromBeat = 0, toBeat = 0, originBeat = 0;
    double trimSec = 0;        // pre-roll at the start of the render, cut from every output file
    double songStartSec = 0;   // song time of the first sample written
    bool loop = false;         // render --loop: the bars alone (no pre-roll), their tail folded back onto their start
    double loopSec = 0;        // the loop's length (every output file is exactly this long)
};

struct KeyMark {
    double beat;          // where the key starts
    int tonic;            // pitch class 0-11
    bool minor;           // minor-type (minor, dorian, phrygian): detection only tells major from minor
    int mode = -1;        // declared modes: 0 major, 1 minor, 2 dorian, 3 phrygian, 4 lydian, 5 mixolydian (-1 = from minor)
    bool checks = true;   // "checks": false = chromatic on purpose here: lint --harmony reports nothing in this key's bars
};

struct Job {
    int sampleRate = 48000;
    int blockSize = 512;
    TempoMap tempo;
    int tsigNum = 4, tsigDen = 4;   // the meter at bar 1 (meter: with its changes)
    MeterMap meter;
    double tail = 3.0;          // seconds rendered after the last note-off
    double warmup = 0.4;        // seconds of wall-clock settling after activation
    double length = 0;          // optional fixed length in seconds (0 = auto)
    double leadIn = 0;          // seconds of silence written before the audio in every output file
    std::vector<std::string> appliedDefaults;   // settings that came from the user's defaults file
    bool hasNormalize = false;
    double normalizeDb = -1.0;  // mix peak target when normalizing
    std::vector<Track> tracks;
    std::vector<Bus> buses;
    nlohmann::json masterFx = nlohmann::json::array();
    double masterGainDb = 0;
    GainCurve masterGainAutomation; // dB added to the master gain over time (fades, rides)
    double masterFirstSoundBeat = 1e18;          // earliest note reaching the master
    std::vector<std::string> masterWarnings;     // found while parsing (late gain curves)
    bool hasMasterLoudness = false;
    double masterLoudness = -14;    // target integrated LUFS after the master chain (gain into the chain is found)
    std::string loudnessGain = "peak";
    bool levelFixed = false;        // render --level-from: reuse another render's master gains instead of targeting
    double fixedLoudnessGainDb = 0, fixedNormalizeGainDb = 0;   // where the target's gain goes: "peak" (before the trailing clip/limiter run), "limiter" (before the last limiter), "start"
    int stemBits = 32;              // 32 float, 24, 16, or 0 = no stem files
    std::vector<DeliverySpec> deliver;   // files written next to mix.wav (MP3, FLAC, 16/24-bit WAV)
    std::vector<Marker> markers;  // sections for per-section loudness in the report
    std::vector<KeyMark> keys;    // declared keys by bar, for `lint --harmony` and Apple Loop clips' "key": "song"
    std::vector<std::pair<double, std::string>> chords;   // the declared chords by beat ("chords"), for `lint --harmony`
    RenderWindow window;
    std::string baseDir;       // relative paths resolve from here
    std::string sourcePath;     // the job file (worker processes re-read it); empty = render in process
    int parallel = -1;          // plugin tracks rendered at once in worker processes; 0 = all in this process; <0 = auto
    int retries = 2;            // times a worker whose plugin crashed is started again before the track counts as failed
    bool picture = false;       // render --png / "picture": draw song.png next to mix.wav
    int pictureWidth = 1400;
    bool trackCache = false;    // render --cache: reuse tracks whose audio can't have changed (track_cache.hpp)
    nlohmann::json settings;    // the job's top-level settings as parsed (defaults and window included), without
                                // tracks, buses, master and the report-only keys: what every track's audio shares
};

// `useDefaults`: fill in the user's job defaults (off for jobs Wavelength builds internally).
bool parseJob(const nlohmann::json &j, const std::string &baseDir, Job &out, std::string &err, bool useDefaults = true);

// The user's job defaults: top-level settings (e.g. {"leadIn": 1}) a job gets unless it sets them
// itself. Read from $WAVELENGTH_DEFAULTS or defaults.json in platform::dataDir().
nlohmann::json userJobDefaults(std::string *path = nullptr);
int parseKey(const nlohmann::json &k);   // 60, "C4", "F#3", "Bb5" (C4 = 60)

// Note edits: `edits.json` beside a job (docs/job-format.md, "Note edits") changes its notes after whatever
// made the job: move (to another beat, key, length or velocity), delete, add. A note is found by its track,
// its beat and its sounding key (after "transpose"). parseJob applies them; `unmatched` gets (track, what)
// for each edit whose note is no longer there. Returns the job unchanged when there is no edits.json.
nlohmann::json applyNoteEdits(const nlohmann::json &job, const std::string &baseDir,
                              std::vector<std::pair<std::string, std::string>> *unmatched = nullptr);

} // namespace wl
