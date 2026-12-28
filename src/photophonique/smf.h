#pragma once

// Standard MIDI files (docs/DESIGN.md section 5.6): a recording written as a
// type 0 file, and type 0 or 1 files read into a recording, or played from
// the file when they are too long for the memory.

#include <stddef.h>
#include <stdint.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "photophonique/clip.h"

namespace photophonique::smf {

// One track at 480 ticks per quarter note: the tempo, the metre, the notes,
// bends and controllers on channel 1, the end of the track at the length.
// The clip sorted (Clip::sort()).
std::string write(const Clip& clip);
// The memory write() takes for the file, in one block.
size_t room(const Clip& clip);

// A file, read a piece at a time.
class Bytes {
public:
    virtual ~Bytes() = default;
    virtual uint32_t size() const = 0;
    // Up to `n` bytes from `at`: how many, 0 when it can't be read.
    virtual size_t read(uint32_t at, uint8_t* buf, size_t n) = 0;
};

// Reads a file into `clip` (ids left at 0), within the limits of clip.h.
// Returns null, or why the file was refused.
const char* read(Bytes& file, Clip& clip);
const char* read(std::string_view data, Clip& clip);

// What playing a file takes to know beforehand.
struct Info {
    struct Track {
        uint32_t from, to;  // its events, in the file
    };
    struct First {
        uint32_t t;
        uint8_t c, v;
    };
    std::vector<Track> tracks;
    uint32_t division = 0;
    double smpteMs = 0;  // ms per tick in SMPTE time, else 0
    uint32_t notes = 0, bends = 0, ccs = 0;
    uint32_t endTick = 0, endMs = 0;
    bool marked = false;  // an end marker, at markTick
    uint32_t markTick = 0;
    uint32_t length = 0;  // ms
    float bpm = 120;
    int beats = 0;
    bool bendAtStart = false;   // its first bend point is at 0
    std::vector<First> firsts;  // the controllers whose first point comes later
};
// Reads the whole file, a small window in each track: null, or why it can't
// be played. Its size aside, it may hold any number of notes.
const char* check(Bytes& file, Info& info);

// Whether what `info` describes can be held in memory, and edited.
inline bool fits(uint32_t size, const Info& info) {
    return size <= kMaxFile && info.notes <= kMaxNotes && info.bends <= kMaxBends && info.ccs <= kMaxCcs;
}

namespace detail {
class Merge;
}

// Replay's events read from the file as they are needed: those the recorder
// makes of the same recording in memory, in the same order.
class Stream : public ReplayReader {
public:
    // `info` as check() gave it.
    Stream(std::shared_ptr<Bytes> file, const Info& info);
    ~Stream() override;
    bool next(ReplayEvent& e) override;
    void restart() override;
    bool failed() const override { return failed_; }

private:
    void pull();
    void fill();
    void close(uint8_t n, uint32_t t);

    std::shared_ptr<Bytes> file_;
    const Info info_;
    std::unique_ptr<detail::Merge> merge_;
    ReplayEvent ahead_{};  // read, and not yet in a group
    bool last_ = false;    // it is the file's end
    bool over_ = false;    // and taken
    std::vector<ReplayEvent> group_;  // one millisecond's
    size_t at_ = 0;
    uint32_t open_[128] = {};    // each note's start + 1, 0 when it isn't held
    std::vector<uint8_t> carry_;  // notes that end at carryAt_, a millisecond after they began
    uint32_t carryAt_ = 0;
    bool first_ = true, done_ = false, failed_ = false;
};

}  // namespace photophonique::smf
