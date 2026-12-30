#pragma once
#include "PhraseModel.h"
#include "../dsp/VoiceEvent.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

/**
 * Phrase sequencer — the scheduler around PhraseModel
 * (docs/PHRASE_SEQ_CONCEPT.md §5).
 *
 * Time runs in quarter notes: the host PPQ position when the host drives the
 * transport, otherwise quarters counted since start(). The bar index follows
 * from that position and the time signature, and everything the model plays
 * is a function of the bar index, so a locate plays what continuous playback
 * plays there (§3.9).
 *
 * Threads:
 *  - Audio thread: setConfig / setTimeSignature / keyOn / keyOff / start /
 *    stop / allNotesOff / processBlock. No allocation, no locks: `out` must
 *    have spare capacity (the processor reserves it).
 *  - Message thread: the stored-motif API (dice / keep / fromSteps / undo /
 *    setStoredMotif). A host may restore its state (setStoredMotif) off the
 *    message thread, so the writers take editMutex; the audio thread never
 *    does. The stored motif reaches the audio thread through a
 *    seqlock of relaxed atomic words; the audio thread tries once per block
 *    and keeps the previous motif when it catches a write in progress. The
 *    motif the audio thread plays goes back the same way, so Keep stores
 *    what was heard and not a message-thread recomputation of it.
 *  - GUI: the *ForGui atomics and readView().
 *
 * One instance plays one part; T5ynthPhraseParts runs the four of them.
 *
 * Strands: the main line is strand −1 (for Stab the whole chord), the layer
 * 5..8. T5ynthPhraseParts turns them into the voices' source ids.
 */
class T5ynthPhraseSequencer
{
public:
    T5ynthPhraseSequencer();

    void prepare(double sampleRate);

    // ── Audio thread ─────────────────────────────────────────────────────
    void setConfig(const PhraseModel::Config& cfg);
    /** Host time signature; 4/4 when the host reports none. */
    void setTimeSignature(int numerator, int denominator);

    /** Keys harmony (§3.3): the chord is the set of keys pressed since all keys
     *  were last up, its lowest key the root. A change applies at the next beat. */
    void keyOn(int note);
    void keyOff(int note);
    void clearKeys();

    /** Runs from `atQ` quarters on the internal transport; under host sync
     *  from the host's position. */
    void start(double atQ = 0.0);
    /** The transport stops: the next start() plays from the stored motif. */
    void stop();
    /** The part is switched off while the transport runs on: the next start()
     *  goes on with the line it has reached by then (follow). */
    void pause();
    /** The transport starts (`runs`, at `atQ` on the own count) or stops,
     *  whether the part is on or off: drops the line an Evolve turn made the
     *  starting point (`turned`), so that each playback starts from the stored
     *  motif. A part that is off follows it from here. start() and stop() are
     *  enough for a part that is on. */
    void newPlayback(bool runs, double atQ = 0.0);
    bool isRunning() const { return running; }

    /** Note-offs for every sounding note at `sampleOffset`; clears all pending
     *  offs and held notes. Does not change running or position. */
    void allNotesOff(std::vector<VoiceEvent>& out, int sampleOffset = 0);

    /** Appends this block's events to `out`. `hostSync`: `hostPpq` is the
     *  block start position in quarters; otherwise the internal count runs.
     *  While stopped it emits nothing and brings the view up to date
     *  (updateStoppedView). */
    void processBlock(int numSamples, double bpm, bool hostSync, double hostPpq,
                      std::vector<VoiceEvent>& out);

    /** Stopped: brings the view up to date with the stored motif, the
     *  configuration, the time signature and the keys, as processBlock does
     *  while stopped; for a reader of the view in a block that does not run
     *  processBlock (Phrase -> Step). Does nothing while running. */
    void updateStoppedView();

    /** Stopped: whether the next processBlock, after setConfig(`c`) and
     *  setTimeSignature(`numerator`, `denominator`), would change the view —
     *  the stored motif, the configuration, the time signature or the keys
     *  differ from what it shows. The processor keeps an idle block awake on
     *  it, so a change made while silent reaches the view. False while
     *  running. */
    bool viewPendingWhileStopped(const PhraseModel::Config& c, int numerator, int denominator) const;

    /** A host position further than this from the expected one is a locate. */
    static constexpr double kJumpQ = 0.01;
    /** The bar's length in quarters, from the time signature. */
    double getBarLength() const { return barLenQ; }

    /** Slide time: 25 % of a step, 10..200 ms (as the step sequencer). */
    float getGlideTime(double bpm) const;

    // ── Message thread: the stored motif ─────────────────────────────────
    /** Publishes `m` as the stored motif (no undo entry; preset / state load). */
    void setStoredMotif(const PhraseModel::Motif& m);
    /** The stored motif; its origin is kOriginAtNextEntry until it was heard.
     *  Callable from any thread (state save). */
    PhraseModel::Motif getStoredMotif() const;
    /** What the part plays from, for another part to take over: the stored
     *  motif, or once Evolve was turned in the playback running, the line
     *  heard, as keep() would store it. `evolve`: Evolve as set now, which
     *  the phrase playing may not have latched yet. */
    PhraseModel::Motif getPlayedMotif(float evolve) const;

    /** New seed, new motif from it. Origin: the phrase now playing, or the
     *  phrase where playback next starts when the transport is stopped. */
    void dice(const PhraseModel::Config& cfg, std::uint32_t newSeed);
    /** Stores the motif heard in the phrase now playing (or last played) as
     *  the new motif, so playback goes on unchanged; after a stop it starts
     *  from the phrase where playback resumes, entering it as heard only if
     *  that is the phrase it was heard in. A phrase before the stored
     *  motif's origin played the motif itself: Keep keeps that origin,
     *  running or stopped. Does nothing and returns false while the stored
     *  motif has not been heard yet: it is then itself what would be kept. */
    bool keep();
    /** Stores the motif analysed from step-sequencer steps; origin as dice.
     *  Returns false and changes nothing when no step in the bars the
     *  analysis reads is enabled (motifFromSteps: at most two bars). */
    bool fromSteps(const PhraseModel::StepInput* steps, int count, const PhraseModel::Config& cfg);
    /** One level: returns to the motif before the last dice / keep / fromSteps. */
    bool undo();
    bool canUndo() const { return hasUndo.load(std::memory_order_relaxed); }

    // ── GUI ──────────────────────────────────────────────────────────────
    std::atomic<int> currentStepForGui { -1 };    // step of the bar's grid, −1 stopped
    std::atomic<int> currentBarForGui { 0 };
    std::atomic<int> currentPhraseForGui { 0 };
    std::atomic<std::uint32_t> chordForGui { 0 };   // rootPc | iv1+1 << 4 | iv2+1 << 9 | iv3+1 << 14
    /** Set on every bar entry in continuous playback (drift-regen sync). */
    std::atomic<bool> barStartFlag { false };
    /** Bumped whenever the published bar view changes. */
    std::atomic<std::uint32_t> viewGeneration { 0 };

    /** The rendered bar's steps as the phrase view shows them: the bar
     *  playing, and while stopped the first bar, where playback starts on the
     *  sequencer's own transport. Returns the number of steps. Tear-tolerant:
     *  a step read mid-update is redrawn on the next generation. */
    int readView(std::array<PhraseModel::StepView, PhraseModel::kMaxBarSteps>& out) const;
    /** chordForGui decoded: the chord the bar the view shows plays, the one
     *  it starts on; under Keys, from the beat a new held chord takes effect
     *  on, that chord. */
    PhraseModel::Chord readChord() const;

private:
    // ── Motif hand-off ───────────────────────────────────────────────────
    /** A motif (its lead-in included) plus five tag words behind a seqlock of
     *  relaxed atomic words.
     *  Writers must be serialised by the caller (toAudio: editMutex, so the
     *  message thread and a host's state-restore thread can both write;
     *  heard: the audio thread alone). Any number of readers on any threads;
     *  a read that catches a write in progress fails and is retried by the
     *  caller. */
    class MotifChannel
    {
    public:
        MotifChannel();
        struct Tags { std::uint32_t a = 0, b = 0, c = 0, d = 0, e = 0; };
        void write(const PhraseModel::Motif& m, const Tags& tags);
        bool tryRead(PhraseModel::Motif& m, Tags& tags, std::uint32_t& seqRead) const;
        /** The sequence number; even when no write is in progress. */
        std::uint32_t sequence() const { return seq.load(std::memory_order_relaxed); }
    private:
        static constexpr int kHeader = 20;   // see write()
        static constexpr int kWords = 2 * PhraseModel::kMaxMotifSteps + kHeader;
        std::atomic<std::uint32_t> seq { 0 };
        std::array<std::atomic<std::uint32_t>, kWords> words;
    };
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
    static_assert(std::atomic<int>::is_always_lock_free);

    /** Message → audio: the stored motif. Tag A = 1 when Keep stored it. */
    MotifChannel toAudio;
    std::uint32_t toAudioSeen = 0;       // audio thread: toAudio sequence of liveMotif
    void publish(const PhraseModel::Motif& m, bool kept = false);
    /** Audio thread: adopts a newly stored motif as liveMotif. */
    void takeStoredMotif();

    /** Audio → message: the motif heard in the current phrase (evoCur), as
     *  Keep stores it: with the motif its first bar enters from (evoPrev) as
     *  the lead-in, or before the origin, where the starting point itself
     *  plays, with that one's own. Its origin is the starting point's. Tag A =
     *  the toAudio sequence it was derived from, tag B = its phrase, tag C =
     *  the stored motif's origin, tag D = 1 when it evolves from the line
     *  Evolve was turned on (turnedFrom), tag E = Evolve as its phrase
     *  latched it (the float's bits). */
    MotifChannel heard;
    void publishHeard();
    struct Heard { PhraseModel::Motif motif; int phrase = 0; int storedOrigin = PhraseModel::kOriginAtNextEntry;
                   bool turned = false; float evolve = 0.0f; };
    /** The heard motif, if it was derived from the stored motif of toAudio
     *  sequence `storedSeq`. */
    bool readHeard(Heard& h, std::uint32_t storedSeq) const;

    /** The phrase the motif heard now belongs to (audio thread writes);
     *  kOriginAtNextEntry while stopped. */
    std::atomic<int> editOrigin { PhraseModel::kOriginAtNextEntry };

    // Message-side copies, under editMutex (the stored-motif writers may run
    // on the message thread and on a host's state-restore thread at once).
    std::mutex editMutex;
    PhraseModel::Motif stored, undoMotif;
    std::atomic<bool> hasUndo { false };
    /** A stored motif published as kOriginAtNextEntry gets its origin when it
     *  is first heard. The stored origin with that applied, and the adoption
     *  of it before every edit, so Undo republishes a motif as it was heard
     *  rather than anchoring it anew. */
    int resolvedStoredOrigin() const;
    void adoptResolvedOrigin();

    // ── Audio-thread state ───────────────────────────────────────────────
    double sampleRate = 44100.0;
    bool running = false;
    PhraseModel::Config cfg;
    bool cfgValid = false;
    int tsNum = 4, tsDen = 4;
    double barLenQ = 4.0;

    PhraseModel::Motif liveMotif;        // stored motif as the audio thread knows it
    // The line played when Evolve last took a new value in this playback: from
    // there on the motif evolves from it instead of from liveMotif, as if Keep
    // had stored it, while the stored motif stays (§3.8).
    PhraseModel::Motif turnedFrom;
    bool turned = false;
    double turnedPhraseQ = 0.0;          // the phrase length in quarters that numbered its origin
    /** turnedFrom's origin as the phrases are numbered now. */
    int turnedOrigin() const;
    // Where the line has got to. It goes on through the bars of a playback
    // whether the part sounds or is off (pause), so that a part switched on
    // again plays the line it would have reached.
    bool rolling = false;                // the transport runs, with the part on or off
    bool following = false;              // it has entered a bar with a motif that has its origin
    bool tracked = false;                // it goes on from lineQ; false: a start or a locate
    double lineQ = 0.0;                  // the start of the bar entered last
    float lineEvolve = 0.0f;             // Evolve as that bar's phrase latched it
    /** Playback enters bar `newBar`: latches Evolve at a phrase entry, and
     *  makes the line that played the starting point when the value is new. */
    void follow(int newBar);
    bool motifTaken = false;             // the last block took a stored motif while following
    /** The part is off: follows the bars this block enters. */
    void followWhileOff(int numSamples, double bpm, bool hostSync, double hostPpq);
    /** A block starts at `q0`: whether it goes on from the one before. */
    void checkLocate(double q0, bool hostSync);
    /** The motif of `phrase` and the one it enters from, from fitted. */
    void lineOf(int phrase, float evolve, PhraseModel::Motif& line, PhraseModel::Motif& before) const;
    PhraseModel::Motif fitted;           // the starting point, fitted to cfg
    PhraseModel::Motif fittedLeadIn;     // fitted's lead-in, fitted (when it has one)
    bool motifDirty = false;             // the heard motif may differ: refit, rebuild evolution
    bool renderDirty = false;            // the bar renders differently: re-render it
    /** fitted and fittedLeadIn, from turnedFrom or else from `m`. */
    void refit(const PhraseModel::Motif& m);
    float latchedEvolve = 0.0f;          // Evolve the phrase rendered has latched
    float evoNextEvolve = 0.0f;          // Evolve evoNext was derived with

    // Heard motifs of the phrases around the current bar; evoPrev is the
    // motif the current phrase enters from, which for the origin phrase is
    // the kept lead-in when it has one (leadsInto). evoNext is the next
    // phrase's with the Evolve set now, the one it latches at its entry.
    PhraseModel::Motif evoPrev, evoCur, evoNext;
    int evoPhrase = 0;
    bool evoValid = false;
    void rebuildEvolution(int phrase);
    void advanceEvolution(int phrase);
    /** evoNext for the phrase after `phrase`: evoCur, evolved on by cfg.evolve
     *  unless both lie before the origin. */
    void deriveNext(int phrase);
    /** The kept lead-in leads into `phrase`: it is the origin, and the phrase
     *  the lead-in preceded when it was heard. */
    bool leadsInto(int phrase) const;
    PhraseModel::Config latchedConfig() const;

    // Keys
    std::uint16_t keysMask = 0;          // pitch classes of the current latch
    int keysLowest = 128;
    int keysDown = 0;
    std::array<std::uint8_t, 128> keyIsDown {};
    PhraseModel::Chord keysChord {};     // in effect
    PhraseModel::Chord keysPending {};
    bool keysChanged = false;
    bool keysEverSet = false;
    PhraseModel::Chord currentKeysChord() const;

    // Transport
    double posQ = 0.0;                   // internal position (quarters)
    double expectedQ = 0.0;              // where the next block should start
    double playedQ = 0.0;                // how far playback has reached since it entered
    bool positioned = false;             // false → (re)enter at the next block
    bool lastHostSync = false;

    // Current bar
    int bar = 0;
    double barStartQ = 0.0;
    PhraseModel::BarRender render, scratch;
    int nextEvent = 0;                   // index into render.events
    // Keys: the chord the bar before ended on (a locate: the chord held at
    // it), set at the bar entry, and the voicing the bar before ended on.
    PhraseModel::Chord entryChord {};
    std::array<int, PhraseModel::kMaxVoices> entryVoicing {};
    int entryVoicingCount = 0;

    // Sounding notes. `ownQ` is the note's own off (Event::gateOffQ, gate x
    // its step); `q` is that, bounded by its line's and its strand's next
    // onset in the render now playing (endPendingByNextOnset).
    struct PendingOff { double q; double ownQ; int note; int strand; PhraseModel::Line line; };
    static constexpr int kMaxPending = 128;
    std::array<PendingOff, kMaxPending> pending {};
    int pendingCount = 0;
    static constexpr int kStrandSlots = 6 + PhraseModel::kMaxVoices;   // strands −1..4, a layer's voices from 5
    std::array<int, kStrandSlots> heldNote {};
    static int slotOf(int strand) { return strand + 1; }

    // GUI view
    std::array<std::atomic<std::uint32_t>, PhraseModel::kMaxBarSteps> viewWords;
    std::atomic<int> viewSteps { 0 };
    void publishView();

    void enterBar(int newBar, bool continuous);
    void renderCurrent();
    /** Stopped: something the first bar's render depends on changed since it
     *  was rendered (the stored motif once taken, the configuration, the
     *  time signature, the keys). */
    bool stoppedViewStale() const;
    void releaseUnusedHeld(int fromIndex, std::vector<VoiceEvent>& out, int offset);
    /** Sets each pending off to its own off, ended no later than its line's
     *  or its strand's first onset in render.events from `fromIndex` on. */
    void endPendingByNextOnset(int fromIndex);
    /** Another event of the same strand starts at render.events[index]'s onset. */
    bool sharesOnset(int index) const;
    void emitOn(int index, std::vector<VoiceEvent>& out, int offset);
    /** render.events[index] is not started (no sample to sound in): a held
     *  note it would have continued or ended ends at `offset`. */
    void skipOn(int index, std::vector<VoiceEvent>& out, int offset);
    void emitOff(int note, int strand, std::vector<VoiceEvent>& out, int offset);
    void flushPendingFor(int note, int strand, std::vector<VoiceEvent>& out, int offset);
    void addPending(double q, double ownQ, int note, int strand, PhraseModel::Line line,
                    std::vector<VoiceEvent>& out, int offset);
};
