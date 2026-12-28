#include "photophonique/parts.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>

#include "tesser/api.h"
#include "tesser/file_session.h"
#include "tesser/remote.h"

namespace photophonique {

using tesser::Status;

// Rendering.

PartRenderer::PartRenderer(const Midi& midi, int slot, std::unique_ptr<ReplayReader> events)
    : slot_(slot), events_(std::move(events)), midi_(new Midi(none_)) {
    memcpy(midi_->outputs, midi.outputs, sizeof(midi_->outputs));
    memcpy(midi_->frequencies, midi.frequencies, sizeof(midi_->frequencies));
    midi_->bendTarget = midi.bendTarget;
    midi_->bendSemitones = midi.bendSemitones;
    midi_->bendDuty = midi.bendDuty;
    for (const CcMapping& m : midi.controllers.mappings) {
        if (m.slot == slot && Controllers::partHas(m)) midi_->controllers.mappings.push_back(m);
    }
    midi_->remote(this);
    ahead_ = events_->next(next_);
}

PartRenderer::~PartRenderer() = default;

void PartRenderer::restart() {
    // A Midi that hasn't played: no note held, no bend, no value written.
    std::unique_ptr<Midi> fresh(new Midi(none_));
    memcpy(fresh->outputs, midi_->outputs, sizeof(fresh->outputs));
    memcpy(fresh->frequencies, midi_->frequencies, sizeof(fresh->frequencies));
    fresh->bendTarget = midi_->bendTarget;
    fresh->bendSemitones = midi_->bendSemitones;
    fresh->bendDuty = midi_->bendDuty;
    fresh->controllers.mappings = std::move(midi_->controllers.mappings);
    fresh->remote(this);
    midi_ = std::move(fresh);
    memset(held_, 0, sizeof(held_));
    for (int i = 0; i < kMaxOutputs; i++) now_[i] = sent_[i] = Out();
    events_->restart();
    ahead_ = events_->next(next_);
    t_ = 0;
    done_ = false;
    empty_ = true;
}

void PartRenderer::play(int slot, int output, bool on, double hz, float duty) {
    if (slot != slot_ || output < 1 || output > kMaxOutputs) return;
    Out& o = now_[output - 1];
    o.known = o.moved = true;
    o.on = on;
    if (on) {
        o.hz = hz;
        o.duty = duty;
    }
}

Status PartRenderer::write(int slot, std::string_view path, std::string_view json, bool inPart) {
    if (slot == slot_ && inPart) line(path, json);
    return Status::Ok;
}

void PartRenderer::line(std::string_view path, std::string_view json) {
    char ms[12];
    snprintf(ms, sizeof(ms), "%" PRIu32 " ", t_);
    out_->append(ms).append(path).append(" ").append(json).append("\n");
    empty_ = false;
}

bool PartRenderer::more(uint32_t length, size_t events, std::string& out) {
    if (done_) return false;
    out_ = &out;
    size_t played = 0;
    while (ahead_ && played < events) {
        t_ = next_.t;
        for (; ahead_ && next_.t == t_; ahead_ = events_->next(next_), played++) replay(*midi_, held_, next_);
        // Each output where this millisecond leaves it.
        for (int i = 0; i < kMaxOutputs; i++) {
            Out& o = now_[i];
            Out& was = sent_[i];
            if (!o.moved) continue;
            o.moved = false;
            char path[24], json[80];
            if (!o.on) {
                if (was.known && !was.on) continue;
                snprintf(path, sizeof(path), "/outputs/%d/on", i + 1);
                line(path, "false");
            } else {
                snprintf(path, sizeof(path), "/outputs/%d", i + 1);
                // A note gives its whole state, whatever was done to the
                // output meanwhile; a bend what it moves.
                bool whole = !was.known || !was.on;
                bool hz = whole || o.hz < was.hz || o.hz > was.hz;
                bool duty = whole || o.duty < was.duty || o.duty > was.duty;
                if (!hz && !duty) continue;
                int n = snprintf(json, sizeof(json), "{%s", whole ? "\"on\":true," : "");
                if (hz) n += snprintf(json + n, sizeof(json) - static_cast<size_t>(n), "\"frequency\":%.8g%s", o.hz, duty ? "," : "");
                if (duty) n += snprintf(json + n, sizeof(json) - static_cast<size_t>(n), "\"duty\":%.5g", static_cast<double>(o.duty));
                snprintf(json + n, sizeof(json) - static_cast<size_t>(n), "}");
                line(path, json);
            }
            was = o;
        }
    }
    if (!ahead_) {
        // Its length is its last line's time: one that changes nothing.
        bool nothing = empty_;
        t_ = length;
        line("/part", "{}");
        empty_ = nothing;
        done_ = true;
    }
    out_ = nullptr;
    return !done_;
}

// The parts.

Parts::Parts(tesser::Api& api, Midi& midi, Ensemble& ensemble, Recorder& recorder, NetworkTime& time)
    : api_(api),
      midi_(midi),
      ensemble_(ensemble),
      recorder_(recorder),
      time_(time),
      client_(api),
      upload_(api) {
    ensemble.parts(this);
    recorder.sync(this);
}

uint32_t Parts::mapsHash() const {
    uint32_t h = 0;
    auto add = [&h](const void* p, size_t n) { h = tesser::detail::crc32(static_cast<const uint8_t*>(p), n, h); };
    add(midi_.outputs, sizeof(midi_.outputs));
    add(midi_.frequencies, sizeof(midi_.frequencies));
    add(&midi_.bendTarget, sizeof(midi_.bendTarget));
    add(&midi_.bendSemitones, sizeof(midi_.bendSemitones));
    add(&midi_.bendDuty, sizeof(midi_.bendDuty));
    for (const CcMapping& m : midi_.controllers.mappings) {
        if (!Controllers::partHas(m)) continue;
        add(&m.cc, sizeof(m.cc));
        add(&m.slot, sizeof(m.slot));
        add(m.path.c_str(), m.path.size() + 1);
        add(&m.min, sizeof(m.min));
        add(&m.max, sizeof(m.max));
        add(&m.curve, sizeof(m.curve));
        add(&m.centred, sizeof(m.centred));
        add(&m.deadband, sizeof(m.deadband));
        add(&m.threshold, sizeof(m.threshold));
    }
    return h;
}

std::string Parts::path(int slot, const char* below) {
    tesser::RemoteNode* n = ensemble_.node(slot);
    return n && n->online() ? std::string("/peers/") + n->name() + below : std::string();
}

void Parts::lookForChanges() {
    uint32_t maps = mapsHash();
    if (recorder_.revision() != recording_ || maps != maps_) {
        recording_ = recorder_.revision();
        maps_ = maps;
        revision_++;
        changedAtMs_ = nowMs_;
        // Changed while it plays: the nodes' parts are of what it was.
        leave();
    }
    for (int i = 1; i <= RemoteOutputs::kSlots; i++) {
        Slot& s = slots_[i - 1];
        if (s.device == ensemble_.device(i)) continue;
        s = Slot();
        s.device = ensemble_.device(i);
        if (jobSlot_ == i) cancelJob();
    }
}

void Parts::tick(uint32_t nowMs) {
    nowMs_ = nowMs;
    client_.process();
    if (nowMs - checkedAtMs_ >= kCheckMs) {
        checkedAtMs_ = nowMs;
        if (mode == Mode::Preloaded) lookForChanges();
    }
    if (mode != Mode::Preloaded) {
        leave();
        cancelJob();
        return;
    }
    if (active_) {
        if (recorder_.loop != loop_) {
            loop_ = recorder_.loop;
            for (int i = 1; i <= RemoteOutputs::kSlots; i++) {
                if (slots_[i - 1].wanted) ensemble_.send(i, "/part/loop", loop_ ? "true" : "false");
            }
        }
        verify(nowMs);
    }
    prepare(nowMs);
}

// Preparing: while the recorder is stopped, one slot after the other.

void Parts::prepare(uint32_t nowMs) {
    if (job_ != Job::None && (jobRevision_ != revision_ || recorder_.state() != Recorder::State::Stopped)) {
        cancelJob();
    }
    if (job_ == Job::Measure) return measure();
    if (job_ != Job::None || upload_.active() || recorder_.state() != Recorder::State::Stopped ||
        nowMs - changedAtMs_ < kSettleMs || recorder_.revision() != recording_) {
        return;
    }
    for (int i = 1; i <= RemoteOutputs::kSlots; i++) {
        Slot& s = slots_[i - 1];
        if (s.device.empty() || path(i, "").empty()) continue;
        if (current(s) && s.state != State::Waiting) continue;
        if (current(s) && s.retryAtMs && static_cast<int32_t>(nowMs - s.retryAtMs) < 0) continue;
        s.revision = revision_;
        s.state = State::Waiting;
        s.retryAtMs = 0;
        job_ = Job::Measure;
        jobSlot_ = i;
        jobId_++;
        jobRevision_ = revision_;
        {
            std::unique_ptr<ReplayReader> events = recorder_.reader();
            if (!events) return endJob(State::Nothing);
            renderer_.reset(new PartRenderer(midi_, i, std::move(events)));
        }
        text_.clear();
        size_ = 0;
        crc_ = 0;
        return;
    }
}

void Parts::measure() {
    const uint64_t from = recorder_.timeUs();
    bool more = true;
    for (size_t events = 0; more; events += kSlice) {
        if (events >= kMeasureEvents || recorder_.timeUs() - from >= kMeasureUs) return;
        text_.clear();
        more = renderer_->more(recorder_.clip().length, kSlice, text_);
        size_ += text_.size();
        crc_ = tesser::detail::crc32(reinterpret_cast<const uint8_t*>(text_.data()), text_.size(), crc_);
    }
    if (renderer_->failed()) return endJob(State::Failed, "the recording's file couldn't be read");
    if (renderer_->empty()) return endJob(State::Nothing);
    ask();
}

void Parts::ask() {
    job_ = Job::Ask;
    const uint32_t id = jobId_;
    bool sent = client_.get(path(jobSlot_, "/part/crc"), [this, id](Status st, JsonVariantConst body) {
        if (id != jobId_ || job_ != Job::Ask) return;
        if (st == Status::NotFound) return endJob(State::Failed, "it has no timeline to play a part with: update it");
        if (st != Status::Ok) return endJob(State::Waiting);
        if (body.is<uint32_t>() && body.as<uint32_t>() == crc_) return endJob(State::Ready);
        upload();
    });
    if (!sent) endJob(State::Waiting);
}

void Parts::upload() {
    job_ = Job::Upload;
    slots_[jobSlot_ - 1].state = State::Sending;
    renderer_->restart();
    text_.clear();
    textAt_ = 0;
    whole_ = false;
    const uint32_t id = jobId_;
    // Both run in the background task, without the API lock.
    auto source = [this, id](uint64_t offset, uint8_t* buf, size_t cap) { return read(id, offset, buf, cap); };
    auto done = [this, id](Status st, JsonVariantConst body) {
        const char* why = body["message"];
        uploaded(id, st, why ? why : tesser::toString(st));
    };
    tesser::UploadOptions options;
    options.post = post;
    if (!upload_.start(path(jobSlot_, "/part/content"), size_, source, done, options)) endJob(State::Waiting);
}

int Parts::read(uint32_t job, uint64_t offset, uint8_t* buf, size_t cap) {
    for (;;) {
        // A few events at a time: other tasks have the API in between.
        tesser::Lock lock(api_);
        if (job != jobId_ || job_ != Job::Upload || jobRevision_ != revision_ ||
            recorder_.revision() != recording_) {
            return 0;
        }
        if (offset < textAt_) {
            renderer_->restart();
            text_.clear();
            textAt_ = 0;
            whole_ = false;
        }
        // The lines before the offset aren't asked again, but for a chunk
        // refused: rendered from the start then.
        size_t behind = static_cast<size_t>(std::min<uint64_t>(offset - textAt_, text_.size()));
        if (behind) {
            text_.erase(0, behind);
            textAt_ += behind;
        }
        if (textAt_ == offset && (text_.size() >= cap || whole_)) {
            size_t n = std::min(cap, text_.size());
            memcpy(buf, text_.data(), n);
            return static_cast<int>(n);
        }
        if (whole_) return 0;  // past the end
        if (renderer_->failed()) return 0;
        whole_ = !renderer_->more(recorder_.clip().length, kSlice, text_);
    }
}

void Parts::uploaded(uint32_t job, Status status, std::string why) {
    tesser::Lock lock(api_);
    if (job != jobId_ || job_ != Job::Upload) return;
    switch (status) {
        case Status::Ok:
            return endJob(State::Ready);
        case Status::Busy:
        case Status::Timeout:
        case Status::NotAllowed:  // it plays
            return endJob(State::Waiting);
        case Status::TooLarge:
            why += ": its part takes " + std::to_string((size_ + 1023) / 1024) + " KB";
            return endJob(State::Failed, std::move(why));
        default:
            return endJob(State::Failed, std::move(why));
    }
}

void Parts::endJob(State state, std::string error) {
    Slot& s = slots_[jobSlot_ - 1];
    s.state = state;
    s.error = std::move(error);
    s.crc = crc_;
    // 0 is none.
    if (state == State::Waiting) s.retryAtMs = (nowMs_ + kRetryMs) | 1;
    job_ = Job::None;
    jobSlot_ = 0;
    jobId_++;
    renderer_.reset();
    std::string().swap(text_);
    recorder_.forgetEvents();
}

void Parts::cancelJob() {
    if (job_ == Job::None) return;
    upload_.cancel();
    endJob(State::Waiting);
}

// Playing.

void Parts::startNode(int slot) {
    char body[64];
    snprintf(body, sizeof(body), "{\"at\":%" PRIu64 "}", startNet_);
    ensemble_.send(slot, "/part/loop", loop_ ? "true" : "false");
    ensemble_.send(slot, "/part/play", body);
}

uint64_t Parts::starts(uint64_t nowUs) {
    if (mode != Mode::Preloaded || !time_.synced()) return nowUs;
    lookForChanges();
    startNet_ = time_.networkUs(nowUs) + kLeadMs * 1000ull;
    loop_ = recorder_.loop;
    replay_++;
    for (int i = 1; i <= RemoteOutputs::kSlots; i++) {
        Slot& s = slots_[i - 1];
        if (s.state != State::Ready || !current(s) || path(i, "").empty()) continue;
        s.wanted = true;
        active_ = true;
        startNode(i);
        ensemble_.follow(i, true);
    }
    if (!active_) return nowUs;
    verifyAtMs_ = nowMs_ + kLeadMs + 1000;
    return time_.localUs(startNet_);
}

uint64_t Parts::passAt(uint64_t startUs) {
    if (!active_ || !time_.synced()) return startUs;
    uint64_t at = time_.localUs(startNet_);
    int64_t moved = static_cast<int64_t>(at - startUs);
    if (moved < 1000000 && moved > -1000000) return at;
    // Another network time (its reference restarted, or changed): the replay
    // goes on, and has its place in the new one. The nodes do the same.
    startNet_ = time_.networkUs(startUs);
    return startUs;
}

void Parts::passed(uint32_t lengthMs) { startNet_ += lengthMs * 1000ull; }

void Parts::leave() {
    if (!active_) return;
    active_ = false;
    replay_++;
    for (int i = 1; i <= RemoteOutputs::kSlots; i++) {
        Slot& s = slots_[i - 1];
        // One that isn't playing yet may have been told to.
        if (s.wanted && !ensemble_.following(i)) ensemble_.send(i, "/part/stop", "null");
        s.wanted = false;
        ensemble_.follow(i, false);
    }
}

void Parts::verify(uint32_t nowMs) {
    if (static_cast<int32_t>(nowMs - verifyAtMs_) < 0) return;
    verifyAtMs_ = nowMs + kVerifyMs;
    for (int i = 1; i <= RemoteOutputs::kSlots; i++) {
        std::string p = slots_[i - 1].wanted ? path(i, "/part") : std::string();
        if (p.empty()) continue;
        const uint32_t replay = replay_;
        client_.get(p, [this, i, replay](Status st, JsonVariantConst body) { verified(i, replay, st, body); });
    }
}

void Parts::verified(int slot, uint32_t replay, Status status, JsonVariantConst body) {
    Slot& s = slots_[slot - 1];
    if (replay != replay_ || !active_ || !s.wanted || status != Status::Ok) return;
    std::string state = body["state"] | "";
    std::string error = body["error"] | "";
    if (body["crc"].as<uint32_t>() != s.crc) {
        // Another master sent it another part.
        s.wanted = false;
        s.state = State::Waiting;
        ensemble_.follow(slot, false);
        return;
    }
    if (state == "waiting" || state == "playing" || (state == "ended" && !loop_)) {
        // Where the recording is: a whole number of passes from its start.
        int64_t length = static_cast<int64_t>(recorder_.clip().length) * 1000;
        int64_t off = static_cast<int64_t>(startNet_ - body["startedAt"].as<uint64_t>()) % length;
        if (off < 0) off += length;
        if (off < kTogetherUs || length - off < kTogetherUs) {
            ensemble_.follow(slot, true);
            return;
        }
    }
    if (state == "error" && error != "clock not synchronized") {
        // It wouldn't do better a second time.
        s.wanted = false;
        s.state = State::Failed;
        s.error = std::move(error);
        ensemble_.follow(slot, false);
        return;
    }
    // Restarted, back after it gave its master up, or it never heard the
    // start: played from here until it is seen in its part again.
    ensemble_.follow(slot, false);
    startNode(slot);
}

// The tree.

Parts::State Parts::state(int slot) const {
    if (mode != Mode::Preloaded || ensemble_.device(slot).empty()) return State::Off;
    const Slot& s = slots_[slot - 1];
    if (ensemble_.following(slot)) return State::Playing;
    // An edit counts from the moment it is made, looked at or not.
    bool same = current(s) && recorder_.revision() == recording_;
    return same || s.state == State::Sending ? s.state : State::Waiting;
}

std::string Parts::stateText(int slot) const {
    switch (state(slot)) {
        case State::Off:
            return "";
        case State::Nothing:
            return "nothing to play";
        case State::Waiting:
            return "to send";
        case State::Sending:
            return "sending";
        case State::Ready:
            return "ready";
        case State::Playing:
            return "playing";
        case State::Failed:
            return slots_[slot - 1].error;
    }
    return "";
}

void Parts::describe(tesser::Object& o) {
    o.value("timing", mode, {"arrival", "preloaded"})
        .persist()
        .ui("labels", "As played,In time")
        .doc("As played: each controller plays what it is sent, when it arrives. In time: while the recorder is "
             "stopped, each is sent its part of the recording, which they start together");
}

void Parts::describeSlot(tesser::Object& o, int slot) {
    o.value("part", [this, slot] { return stateText(slot); })
        .doc("Its part of the recording, with timing preloaded: to send, sending, ready, playing, nothing to play, "
             "or why it has none; until it is ready, it plays as it is sent")
        .watch();
}

}  // namespace photophonique
