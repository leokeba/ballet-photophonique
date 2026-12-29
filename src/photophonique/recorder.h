#pragma once

// The recorder (docs/DESIGN.md section 5.6): what clients play through
// /midi/send is recorded into the current recording, which replays through
// Midi on the player's clock, looped or not, with overdub, and is edited by
// note and bend point ids. Recordings are Standard MIDI files (smf.h) in
// ClipFiles; one too long for the memory plays from its file, and isn't
// edited here. Everything runs under the API lock: the tree's handlers, and
// poll() from the player's task (platform/esp/player_esp.cpp).

#include <stdint.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <ArduinoJson.h>

#include "photophonique/clip.h"
#include "photophonique/midi.h"
#include "photophonique/smf.h"
#include "tesser/api.h"
#include "tesser/status.h"

namespace photophonique {

struct ClipEntry {
    std::string name;
    uint32_t size = 0;  // bytes
};

// A file on its way in, forgotten unless it is kept.
class ClipUpload {
public:
    virtual ~ClipUpload() = default;
    virtual tesser::Check write(const uint8_t* data, size_t len) = 0;
    // It is whole: to read back and check, null if it couldn't be written.
    // Closed before keep().
    virtual std::unique_ptr<smf::Bytes> finish() = 0;
    // In place of the recording's file.
    virtual bool keep() = 0;
};

// The recordings' files, by name (without ".mid"): recordings/<name>.mid in
// TesserKIT's Files on the device (firmware/main/clip_files.h).
class ClipFiles {
public:
    virtual ~ClipFiles() = default;
    virtual std::vector<ClipEntry> list() = 0;  // by name
    virtual bool read(const std::string& name, std::string& out) = 0;  // at most kMaxFile bytes
    virtual bool write(const std::string& name, std::string_view data) = 0;
    virtual bool remove(const std::string& name) = 0;
    virtual bool rename(const std::string& from, const std::string& to) = 0;
    // The file to read a piece at a time, null if there is none. While it is
    // open, it can't be renamed, replaced or removed.
    virtual std::unique_ptr<smf::Bytes> open(const std::string& name) = 0;
    // A file of `size` bytes about to come for `name`, beside the one there
    // is. Null, and why: no room.
    virtual std::unique_ptr<ClipUpload> upload(const std::string& name, uint64_t size, tesser::Check& why) = 0;
};

// The player's time, and its wake-ups.
class PlayerClock {
public:
    virtual ~PlayerClock() = default;
    virtual uint64_t nowUs() = 0;  // monotonic
    // The schedule changed: poll() again soon, from the player's task.
    virtual void wake() = 0;
};

// Who else plays the recording in time with this replay (docs/DESIGN.md
// section 5.8, parts.h). Under the API lock.
class ReplaySync {
public:
    // Replay starts now, or a little later so that every node can begin
    // together: its start, in the player's time.
    virtual uint64_t starts(uint64_t nowUs) = 0;
    // The start of the pass that began at `startUs`, as the ensemble's clock
    // has it by now.
    virtual uint64_t passAt(uint64_t startUs) = 0;
    // The pass is over, and the next one began as it ended.
    virtual void passed(uint32_t lengthMs) = 0;
    // The recording stops, starts over or changes: the nodes are played from
    // here again.
    virtual void leave() = 0;
    // Around what replay plays, as against what is played live.
    virtual void replaying(bool on) = 0;

protected:
    ~ReplaySync() = default;
};

// Plays one event of a replay through `midi`: overlapping notes of one pitch
// are counted in `held`, and the last to end releases it.
void replay(Midi& midi, uint8_t (&held)[128], const ReplayEvent& e);

class Recorder : public MidiListener {
public:
    enum class State : uint8_t { Stopped, Armed, Recording, Playing };
    static constexpr uint64_t kIdle = UINT64_MAX;
    static constexpr uint32_t kSaveDelayMs = 2000;
    static constexpr uint32_t kThinMs = 10;    // bend points closer than this replace each other
    static constexpr uint32_t kNewLength = 8000;  // a new recording: 4 bars at 120 BPM
    static constexpr size_t kMaxName = 28;
    static constexpr int kMaxCue = 64;

    Recorder(tesser::Api& api, Midi& midi, ClipFiles& files, PlayerClock& clock);

    // Settings, bound by the tree and persisted.
    bool loop = false;
    bool overdub = false;

    // Before begin().
    void sync(ReplaySync* s) { sync_ = s; }

    // After the stored settings are loaded: lists the recordings and loads
    // the current one.
    void begin();

    // The transport.
    tesser::Check record();
    tesser::Check play();
    void stop();
    tesser::Check setPlaying(bool on);  // true plays unless playing; false stops
    tesser::Check cue(int n);           // n-th recording plays; 0 stops
    int lastCue() const { return cue_; }

    // The current recording, "" for none.
    const std::string& recording() const { return name_; }
    tesser::Check choose(const std::string& name);

    // A save taken under the API lock and written outside it (docs/DESIGN.md
    // section 5.6): the file's name and its bytes, from beginSave().
    struct SaveJob {
        std::string name;
        std::string data;
        bool pending = false;
        bool canWait = false;  // without memory for it, tried again kSaveDelayMs later
    };

    // Plays what is due and saves a recording edited kSaveDelayMs ago, from
    // the player's task under the API lock. Returns the microseconds until
    // it should run again, or kIdle until wake(). With `job`, a due save is
    // taken into it instead of written: job.pending is set, the caller writes
    // it with writeSave() outside the lock, then calls endSave() under the
    // lock, and polls again (the return is 0).
    uint64_t poll(SaveJob* job = nullptr);
    // The file's write, from the player's task outside the API lock (the
    // files are thread-safe). Returns whether it was written.
    bool writeSave(const SaveJob& job);
    // The write's end, under the API lock.
    void endSave(const SaveJob& job, bool written);

    // Edits of the current recording (docs/DESIGN.md section 6: `edit`,
    // `quantize`), refused while recording.
    tesser::Check edit(JsonVariantConst body);
    tesser::Check quantize(JsonVariantConst body);
    tesser::Check setLength(uint32_t ms);
    tesser::Check setBpm(float bpm);
    tesser::Check setBeats(uint8_t beats);

    // Recordings.
    static tesser::Check checkName(std::string_view name);
    tesser::Check create(const std::string& name);
    tesser::Check rename(const std::string& from, const std::string& to);
    tesser::Check remove(const std::string& name);
    // A file coming in for `name`, null and why if it can't. From any task:
    // written and checked (smf::check()) without the API lock, then stored
    // under it, in place of the recording of that name.
    std::unique_ptr<ClipUpload> upload(const std::string& name, uint64_t size, tesser::Check& why);
    tesser::Check store(const std::string& name, ClipUpload& upload, const smf::Info& info);
    // A file to download, the current recording saved first; "" if none.
    std::string file(const std::string& name);
    // One too long for that (more than kMaxFile), a piece at a time.
    std::unique_ptr<smf::Bytes> open(const std::string& name) { return files_.open(name); }
    const std::vector<ClipEntry>& entries() const { return entries_; }

    const Clip& clip() const { return clip_; }
    State state() const { return state_; }
    // Raised when what replay plays changes.
    uint32_t revision() const { return revision_; }
    // The current recording is too long for the memory: played from its
    // file, not edited.
    bool playOnly() const { return file_ != nullptr; }
    // What it holds, in words.
    std::string contents() const;
    // Another number for each file a play-only recording is opened from, 0
    // without one: whether a page's copy of it is still the one here.
    uint32_t version() const { return playOnly() ? version_ : 0; }
    // What replay plays, brought up to date: only while stopped, and of a
    // recording in memory.
    const std::vector<ReplayEvent>& events() {
        if (eventsDirty_) rebuild();
        return events_;
    }
    // The same of any recording, from its start: only while stopped, and
    // until revision() changes. Null without a recording.
    std::unique_ptr<ReplayReader> reader();
    uint64_t timeUs() { return clock_.nowUs(); }
    // Their memory back, until they are next played or asked for.
    void forgetEvents() {
        if (replaying_) return;
        stream_.reset();
        std::vector<ReplayEvent>().swap(events_);
        eventsDirty_ = true;
    }
    uint32_t position() const { return position_; }  // ms, as last announced
    tesser::Api& api() { return api_; }

    // MidiListener: what clients play.
    void heard(uint8_t status, uint8_t data1, uint8_t data2, uint32_t ageMs) override;

    // The tree's nodes, announced when they change.
    struct Nodes {
        tesser::Node* state = nullptr;
        tesser::Node* position = nullptr;
        tesser::Node* playing = nullptr;
        tesser::Node* recording = nullptr;
        tesser::Node* length = nullptr;
        tesser::Node* bpm = nullptr;
        tesser::Node* beats = nullptr;
        tesser::Node* notes = nullptr;
        tesser::Node* bends = nullptr;
        tesser::Node* ccs = nullptr;
        tesser::Node* entries = nullptr;
        tesser::Node* playOnly = nullptr;
        tesser::Node* contents = nullptr;
        tesser::Node* version = nullptr;
        tesser::EventNode* full = nullptr;
    };
    Nodes nodes;

private:
    friend void describe(tesser::Object& o, Recorder& recorder);

    // Something replay plays changed.
    void touched();
    bool recording_() const { return state_ == State::Armed || state_ == State::Recording; }
    tesser::Check editable() const;
    int64_t msSince(uint64_t us) const;  // ms from startUs_ to `us`, floored
    uint32_t timeOf(uint64_t us) const;  // a recording's time for a moment
    uint32_t now();                      // the position now, while running
    void startPass(uint64_t nowUs);
    uint64_t playDue(uint64_t nowUs);
    void rebuild();
    void rewind();      // to the start of a pass
    bool upcoming();    // events_[next_] is the next event, if there is one
    void readAhead();
    void releaseHeld();
    void closeNote(uint8_t n, uint32_t t);
    void closeOpen(uint32_t t);
    void addNote(uint32_t t, uint8_t n, uint8_t v);
    void addBend(uint32_t t, int16_t v);
    void addCc(uint32_t t, uint8_t c, uint8_t v);
    void restartPass();  // what a pass records afresh
    void full();
    void finishTake(uint32_t at);
    void dropTake();
    tesser::Check load(const std::string& name, const smf::Info* known = nullptr);
    void adopt(Clip&& c);  // ids given
    void adopt(std::unique_ptr<smf::Bytes> file, const smf::Info& info);
    void none();       // no recording
    void closeFile();  // its file can be renamed, replaced, removed
    void save();
    // Under the lock: copies the current recording into `job` when it has
    // edits to save and isn't being recorded. False when there's nothing to
    // write now (an edit of a recording being written is saved after it).
    bool beginSave(SaveJob& job);
    // Whether `name` is being written outside the lock: file operations on
    // it wait (Busy), so the write can't bring back a removed or renamed file.
    bool writing(const std::string& name) const { return !saving_.empty() && name == saving_; }
    void flush();
    void markDirty();
    void refreshEntries();
    bool exists(const std::string& name) const;
    std::string takeName() const;
    Note* findNote(uint32_t id);
    BendPoint* findBend(uint32_t id);
    CcPoint* findCc(uint32_t id);
    void changedClip();  // notes and bends changed
    void setPosition(uint32_t ms);
    void setState(State s);
    static void announce(tesser::Node* n);

    tesser::Api& api_;
    Midi& midi_;
    ClipFiles& files_;
    PlayerClock& clock_;
    bool begun_ = false;

    Clip clip_;
    std::string name_;
    std::string previous_;  // the current recording before a take
    bool take_ = false;     // recording a new take, not yet a file
    std::vector<ClipEntry> entries_;
    uint32_t nextId_ = 1;

    State state_ = State::Stopped;
    bool replaying_ = false;  // events played: playing, or overdubbing
    uint64_t startUs_ = 0;    // the current pass's start
    uint32_t position_ = 0;
    uint32_t version_ = 0;
    int cue_ = 0;
    bool lead_ = false;  // replay waits for its start (ReplaySync::starts())
    ReplaySync* sync_ = nullptr;
    uint32_t revision_ = 0;

    // Played from its file: what readers share, so that closing it is
    // closing it for them all.
    class SharedFile;
    static constexpr size_t kReadAhead = 64;  // events
    std::shared_ptr<SharedFile> file_;
    smf::Info info_;
    std::unique_ptr<smf::Stream> stream_;
    bool cutSaid_ = false;  // that the file couldn't be read to its end

    // All of them, or the next ones when they are read from the file.
    std::vector<ReplayEvent> events_;
    size_t next_ = 0;
    int64_t playedTo_ = -1;  // ms of this pass whose events were played
    bool eventsDirty_ = true;
    uint8_t held_[128] = {};  // notes replay holds, counted

    uint32_t open_[128] = {};  // recording: the id of each note held
    uint32_t lastBend_ = 0;    // recording: the last bend point of this pass
    uint32_t lastCc_[Controllers::kControllers] = {};  // recording: each controller's last point of this pass
    bool fullSaid_ = false;

    bool dirty_ = false;
    uint64_t dirtyAtUs_ = 0;
    std::string saving_;  // the name a job is being written under, "" none
};

// The /recorder tree (docs/DESIGN.md section 6): api.mount("recorder", recorder).
void describe(tesser::Object& o, Recorder& recorder);

#if defined(ESP_PLATFORM)
// The player (platform/esp/player_esp.cpp, docs/DESIGN.md section 4.2): the
// clock, which does nothing until the task starts, and the task, which
// polls the recorder under the API lock, woken by esp_timer and wake().
PlayerClock& defaultClock();
void startPlayer(tesser::Api& api, Recorder& recorder);
#endif

}  // namespace photophonique
