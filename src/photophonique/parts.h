#pragma once

// Playing in time on several controllers (docs/DESIGN.md section 5.8): each
// node of the ensemble gets its own part of the current recording ahead of
// time, a TesserKIT timeline (its /part), rendered through the key map, the
// bend and the mappings, and plays it on the ensemble's network time. Only
// start, stop and loop cross the network while it plays. What is played live,
// and a node without its part, go as they are played (ensemble.h).

#include <stddef.h>
#include <stdint.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "photophonique/clip.h"
#include "photophonique/ensemble.h"
#include "photophonique/midi.h"
#include "photophonique/recorder.h"
#include "tesser/client.h"
#include "tesser/upload.h"

namespace photophonique {

// The network time the ensemble shares (TesserKIT's NetworkClock on the
// device, firmware/main/main.cpp), and this controller's own beside it.
class NetworkTime {
public:
    virtual ~NetworkTime() = default;
    virtual bool synced() = 0;
    virtual uint64_t networkUs(uint64_t localUs) = 0;
    virtual uint64_t localUs(uint64_t networkUs) = 0;
};

// One slot's part of a recording as the text of a timeline, "<ms> <path>
// <json>" lines, a few events at a time: what Midi would have the node play,
// by playing the recording through a Midi of its own.
class PartRenderer final : private RemoteOutputs {
public:
    // With `midi`'s maps, bend and mappings as they are now, of the
    // recording `events` reads.
    PartRenderer(const Midi& midi, int slot, std::unique_ptr<ReplayReader> events);
    ~PartRenderer();
    // From the start of the recording again.
    void restart();
    // Appends the lines of at least `events` more events (those of one
    // millisecond together) to `out`. False once the part is whole.
    bool more(uint32_t length, size_t events, std::string& out);
    // Nothing in the recording is for this slot, as far as it was rendered.
    bool empty() const { return empty_; }
    // The recording's file couldn't be read: the part isn't whole.
    bool failed() const { return events_->failed(); }

private:
    struct Out {
        bool known = false, on = false, moved = false;
        double hz = 0;
        float duty = 0;
    };
    void play(int slot, int output, bool on, double hz, float duty) override;
    const Names& names() const override { return names_; }
    void namesNode(tesser::Node*) override {}
    tesser::Status write(int slot, std::string_view path, std::string_view json, bool inPart) override;
    void line(std::string_view path, std::string_view json);

    const int slot_;
    std::unique_ptr<ReplayReader> events_;
    ReplayEvent next_{};
    bool ahead_ = false;  // next_ is still to play
    Outputs none_{nullptr, 0};
    std::unique_ptr<Midi> midi_;
    uint8_t held_[128] = {};
    Out now_[kMaxOutputs], sent_[kMaxOutputs];  // as played, and as the part has it
    Names names_;
    uint32_t t_ = 0;
    bool done_ = false;
    bool empty_ = true;
    std::string* out_ = nullptr;
};

class Parts : public ReplaySync {
public:
    enum class Mode : uint8_t { Arrival, Preloaded };
    // Where a slot's part is. Failed: error() says why.
    enum class State : uint8_t { Off, Nothing, Waiting, Sending, Ready, Playing, Failed };

    // The replay starts this long after play: the nodes hear of it, open
    // their part and queue its first lines meanwhile.
    static constexpr uint32_t kLeadMs = 300;
    // Parts are sent once the recording and the maps have been still this
    // long: after the recorder's save (kSaveDelayMs), which needs the heap too.
    static constexpr uint32_t kSettleMs = 3000;
    static constexpr uint32_t kRetryMs = 5000;
    static constexpr uint32_t kCheckMs = 250;   // the maps, looked at for changes
    static constexpr uint32_t kVerifyMs = 2000; // the nodes, asked whether they play
    // Two starts this close are one (its own time a little off, a cue's).
    static constexpr int64_t kTogetherUs = 20000;
    // Events rendered at a time under the API lock.
    static constexpr size_t kSlice = 16;
    // Measuring goes on for this long in each tick, at most so many events.
    static constexpr uint32_t kMeasureUs = 4000;
    static constexpr size_t kMeasureEvents = 512;

    // `midi`, `ensemble` and `recorder` are tied together by it: before the
    // tree is described.
    Parts(tesser::Api& api, Midi& midi, Ensemble& ensemble, Recorder& recorder, NetworkTime& time);

    Mode mode = Mode::Arrival;  // bound by the tree, persisted

    // Runs the uploads' steps (tesser::UploadOptions::post); null: TesserAPI's
    // background task.
    std::function<bool(std::function<void()>)> post;

    // From the device's tick, under the API lock.
    void tick(uint32_t nowMs);

    State state(int slot) const;
    std::string stateText(int slot) const;
    void describe(tesser::Object& o);
    void describeSlot(tesser::Object& o, int slot);

    // ReplaySync
    uint64_t starts(uint64_t nowUs) override;
    uint64_t passAt(uint64_t startUs) override;
    void passed(uint32_t lengthMs) override;
    void leave() override;
    void replaying(bool on) override { ensemble_.replaying(on); }

private:
    struct Slot {
        std::string device;       // whose part this is about
        uint32_t revision = 0;    // of the recording and maps it is about
        State state = State::Waiting;
        uint32_t crc = 0;
        uint32_t retryAtMs = 0;
        std::string error;
        bool wanted = false;      // plays its part in this replay
    };
    // What is being prepared: one slot at a time.
    enum class Job : uint8_t { None, Measure, Ask, Upload };

    uint32_t mapsHash() const;
    bool current(const Slot& s) const { return s.revision == revision_; }
    std::string path(int slot, const char* below);  // "" while not found
    void lookForChanges();
    void prepare(uint32_t nowMs);
    void measure();
    void ask();
    void upload();
    int read(uint32_t job, uint64_t offset, uint8_t* buf, size_t cap);
    void uploaded(uint32_t job, tesser::Status status, std::string why);
    void endJob(State state, std::string error = std::string());
    void cancelJob();
    void verify(uint32_t nowMs);
    void verified(int slot, uint32_t replay, tesser::Status status, JsonVariantConst body);
    void startNode(int slot);

    tesser::Api& api_;
    Midi& midi_;
    Ensemble& ensemble_;
    Recorder& recorder_;
    NetworkTime& time_;
    tesser::LocalClient client_;
    tesser::Upload upload_;

    Slot slots_[RemoteOutputs::kSlots];
    // Raised when the recording or the maps change; which ones it was for.
    uint32_t revision_ = 1;
    uint32_t recording_ = 0;
    uint32_t maps_ = 0;
    uint32_t nowMs_ = 0, changedAtMs_ = 0, checkedAtMs_ = 0;

    Job job_ = Job::None;
    int jobSlot_ = 0;
    uint32_t jobId_ = 0;
    uint32_t jobRevision_ = 0;
    std::unique_ptr<PartRenderer> renderer_;
    std::string text_;  // measuring: the last lines; sending: those around the offset asked
    uint64_t textAt_ = 0;
    uint64_t size_ = 0;
    uint32_t crc_ = 0;
    bool whole_ = false;

    bool active_ = false;    // this replay started with nodes on their parts
    uint32_t replay_ = 0;
    uint64_t startNet_ = 0;  // the pass's start, network time
    bool loop_ = false;      // as the nodes were told
    uint32_t verifyAtMs_ = 0;
};

}  // namespace photophonique
