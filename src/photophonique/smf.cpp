#include "photophonique/smf.h"

#include "photophonique/stable_sort.h"

#include <math.h>

#include <string.h>

#include <algorithm>

namespace photophonique {

void Clip::sort() {
    stableSort(notes.begin(), notes.end(),
                     [](const Note& a, const Note& b) { return a.t != b.t ? a.t < b.t : a.n < b.n; });
    stableSort(bends.begin(), bends.end(), [](const BendPoint& a, const BendPoint& b) { return a.t < b.t; });
    stableSort(ccs.begin(), ccs.end(), [](const CcPoint& a, const CcPoint& b) { return a.t < b.t; });
}

namespace smf {

namespace {

constexpr uint16_t kPpq = 480;

void put32(std::string& s, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) s.push_back(static_cast<char>(v >> shift & 0xFF));
}

void putVlq(std::string& s, uint32_t v) {
    uint8_t buf[5];
    int n = 0;
    buf[n++] = static_cast<uint8_t>(v & 0x7F);
    while (v >>= 7) buf[n++] = static_cast<uint8_t>(0x80 | (v & 0x7F));
    while (n) s.push_back(static_cast<char>(buf[--n]));
}

// The recording's length, when notes run past it: a Marker named "end".
constexpr const char kEndMarker[] = "end";

}  // namespace

size_t room(const Clip& clip) {
    // Each event's three bytes and its delta: 2 bytes, but for the pauses.
    return 256 + (clip.notes.size() * 2 + clip.bends.size() + clip.ccs.size()) * 6;
}

std::string write(const Clip& clip) {
    double bpm = clip.bpm >= kMinBpm && clip.bpm <= kMaxBpm ? clip.bpm : 120.0;
    double ticksPerMs = bpm * kPpq / 60000.0;
    auto tick = [ticksPerMs](uint32_t ms) { return static_cast<uint32_t>(lround(ms * ticksPerMs)); };

    // The notes' ends in order, as indexes: with it, everything is in order
    // already, and merged as it is written. A list of every event was 19 KB
    // in one block for 1200 notes, more than a controller that plays has.
    static_assert(kMaxNotes <= UINT16_MAX, "ends holds indexes");
    std::vector<uint16_t> ends(clip.notes.size());
    for (size_t i = 0; i < ends.size(); i++) ends[i] = static_cast<uint16_t>(i);
    stableSort(ends.begin(), ends.end(), [&](uint16_t x, uint16_t y) {
        return tick(clip.notes[x].t + clip.notes[x].d) < tick(clip.notes[y].t + clip.notes[y].d);
    });

    // The track after its header, in one string: its length is written last.
    std::string track("MThd", 4);
    track.reserve(room(clip));
    put32(track, 6);
    track.append("\x00\x00\x00\x01", 4);  // type 0, one track
    track.push_back(static_cast<char>(kPpq >> 8));
    track.push_back(static_cast<char>(kPpq & 0xFF));
    track.append("MTrk", 4);
    const size_t lengthAt = track.size();
    put32(track, 0);
    uint32_t tempo = static_cast<uint32_t>(lround(60000000.0 / bpm));
    track.append("\x00\xFF\x51\x03", 4);
    track.push_back(static_cast<char>(tempo >> 16 & 0xFF));
    track.push_back(static_cast<char>(tempo >> 8 & 0xFF));
    track.push_back(static_cast<char>(tempo & 0xFF));
    track.append("\x00\xFF\x58\x04", 4);
    track.push_back(static_cast<char>(clip.beats ? clip.beats : 4));
    track.append("\x02\x18\x08", 3);  // a quarter note per beat
    uint32_t at = 0;
    auto put = [&track, &at](uint32_t t, uint8_t b0, uint8_t b1, uint8_t b2) {
        putVlq(track, t - at);
        at = t;
        track.push_back(static_cast<char>(b0));
        track.push_back(static_cast<char>(b1));
        track.push_back(static_cast<char>(b2));
    };
    // At one tick: offs, then bends, controllers, ons, then the end marker.
    const uint32_t none = UINT32_MAX;
    const uint32_t length = tick(clip.length);
    bool marked = false;
    for (size_t off = 0, bend = 0, cc = 0, on = 0;;) {
        uint32_t offAt = off < ends.size() ? tick(clip.notes[ends[off]].t + clip.notes[ends[off]].d) : none;
        uint32_t bendAt = bend < clip.bends.size() ? tick(clip.bends[bend].t) : none;
        uint32_t ccAt = cc < clip.ccs.size() ? tick(clip.ccs[cc].t) : none;
        uint32_t onAt = on < clip.notes.size() ? tick(clip.notes[on].t) : none;
        uint32_t next = std::min(std::min(offAt, bendAt), std::min(ccAt, onAt));
        if (!marked && length < next) {
            marked = true;
            put(length, 0xFF, 0x06, 3);
            track.append(kEndMarker, 3);
        } else if (next == none) {
            break;
        } else if (offAt == next) {
            put(offAt, 0x80, clip.notes[ends[off++]].n, 64);
        } else if (bendAt == next) {
            uint16_t v = static_cast<uint16_t>(clip.bends[bend++].v + 8192);
            put(bendAt, 0xE0, static_cast<uint8_t>(v & 0x7F), static_cast<uint8_t>(v >> 7));
        } else if (ccAt == next) {
            const CcPoint& p = clip.ccs[cc++];
            put(ccAt, 0xB0, p.c, p.v);
        } else {
            const Note& n = clip.notes[on++];
            put(onAt, 0x90, n.n, n.v);
        }
    }
    uint32_t end = std::max(at, length);
    putVlq(track, end - at);
    track.append("\xFF\x2F\x00", 3);

    std::string size;
    put32(size, static_cast<uint32_t>(track.size() - lengthAt - 4));
    track.replace(lengthAt, 4, size);
    return track;
}

namespace {

// A stretch of a file, read through a small window: a recording too long for
// the memory plays from its file (Stream).
struct Reader {
    Bytes* file = nullptr;
    uint8_t* buf = nullptr;
    uint32_t cap = 0;
    uint32_t next = 0;   // where the window's end is in the file
    uint32_t limit = 0;  // where the stretch ends
    const uint8_t* p = nullptr;
    const uint8_t* end = nullptr;
    bool ok = true;
    bool failed = false;  // the file couldn't be read

    void open(Bytes& f, uint8_t* window, uint32_t size, uint32_t from, uint32_t to) {
        *this = Reader();
        file = &f;
        buf = window;
        cap = size;
        next = from;
        limit = to;
    }
    uint32_t left() const { return static_cast<uint32_t>(end - p) + (limit - next); }
    bool fill() {
        if (p < end) return true;
        if (next >= limit || failed) return false;
        size_t n = file->read(next, buf, std::min(cap, limit - next));
        if (!n) {
            failed = true;
            return false;
        }
        next += static_cast<uint32_t>(n);
        p = buf;
        end = buf + n;
        return true;
    }
    uint8_t peek() { return fill() ? *p : uint8_t{0}; }
    uint8_t byte() {
        if (!fill()) {
            ok = false;
            return 0;
        }
        return *p++;
    }
    uint32_t be(int bytes) {
        uint32_t v = 0;
        for (int i = 0; i < bytes; i++) v = v << 8 | byte();
        return v;
    }
    uint32_t vlq() {
        uint32_t v = 0;
        for (int i = 0; i < 4; i++) {
            uint8_t b = byte();
            v = v << 7 | (b & 0x7F);
            if (!(b & 0x80)) return v;
        }
        ok = false;  // longer than 4 bytes
        return 0;
    }
    void skip(uint32_t n) {
        if (n > left()) {
            ok = false;
            p = end;
            next = limit;
            return;
        }
        uint32_t here = std::min(n, static_cast<uint32_t>(end - p));
        p += here;
        next += n - here;  // the window is empty then
    }
};

constexpr const char* kUnreadable = "the file couldn't be read";

}  // namespace

// A file's tracks are merged as they are read, a cursor in each, rather than
// gathered into one list and sorted: a list of every event took up to 64 KB
// in one block before the limits were checked, more than a board without
// PSRAM has free, and a failed allocation aborts (no exceptions).
namespace detail {

// One event of a track, as far as a recording is concerned.
struct Event {
    uint8_t status = 0;  // 0x80, 0x90, 0xB0, 0xE0, 0xFF for a tempo, 0 for anything else
    uint8_t a = 0, b = 0;
    uint32_t tempo = 0;  // µs per quarter note
    uint8_t beats = 0;   // a time signature's, 0 if none
    bool marker = false; // the end marker
    bool end = false;    // the end of the track
};

// Reads the event after its delta time. Null, or why the track is unreadable.
static const char* decode(Reader& tr, uint8_t& running, Event& e) {
    e = Event();
    uint8_t s = tr.peek();
    if (s & 0x80) {
        tr.byte();
    } else {
        if (tr.failed) return kUnreadable;
        if (!running) return "data without a status";
        s = running;
    }
    if (s == 0xFF) {
        uint8_t type = tr.byte();
        uint32_t len = tr.vlq();
        if (!tr.ok || len > tr.left()) return tr.failed ? kUnreadable : "truncated track";
        uint8_t body[3] = {};
        uint32_t head = std::min<uint32_t>(len, sizeof(body));
        for (uint32_t i = 0; i < head; i++) body[i] = tr.byte();
        tr.skip(len - head);
        if (!tr.ok) return kUnreadable;
        if (type == 0x2F) {
            e.end = true;
        } else if (type == 0x51 && len == 3) {
            e.tempo = static_cast<uint32_t>(body[0] << 16 | body[1] << 8 | body[2]);
            if (e.tempo) e.status = 0xFF;
        } else if (type == 0x58 && len >= 1) {
            e.beats = body[0] ? body[0] : uint8_t{4};
        } else if (type == 0x06 && len == 3 && memcmp(body, kEndMarker, 3) == 0) {
            e.marker = true;
        }
        return nullptr;
    }
    if (s == 0xF0 || s == 0xF7) {
        tr.skip(tr.vlq());
        return tr.ok ? nullptr : tr.failed ? kUnreadable : "truncated track";
    }
    if (s >= 0xF0) return "unexpected system message";
    running = s;
    uint8_t a = tr.byte() & 0x7F;
    uint8_t b = 0;
    uint8_t kind = s & 0xF0;
    if (kind != 0xC0 && kind != 0xD0) b = tr.byte() & 0x7F;
    if (!tr.ok) return tr.failed ? kUnreadable : "truncated track";
    if (kind == 0x80 || kind == 0x90 || kind == 0xE0 || (kind == 0xB0 && (a <= 120 || a == 123))) {
        e.status = kind;
        e.a = a;
        e.b = b;
    }
    return nullptr;
}

// A track being read: its next event is at `tick`, unless it is done.
struct Cursor {
    Reader r;
    uint32_t tick = 0;
    uint8_t running = 0;
    bool done = false;

    // Reads the next delta time, or ends at the end of the track's bytes.
    const char* advance() {
        if (!r.left()) {
            done = true;
            return nullptr;
        }
        uint32_t delta = r.vlq();
        if (r.failed) return kUnreadable;
        if (delta > 0x0FFFFFFF - tick) return "file too long";
        tick += delta;
        return nullptr;
    }
};

// The tracks merged in time, the earlier track first at one tick, with the
// tempo map applied.
class Merge {
public:
    Merge(Bytes& file, const Info& info) : file_(file), info_(info) {
        // A window in each track: a file read back and forth costs a seek
        // each time one is empty.
        cap_ = info.tracks.size() > 16 ? 64 : 256;
        windows_.resize(cap_ * info.tracks.size());
        cursors_.resize(info.tracks.size());
    }
    const char* restart() {
        tempo_ = 500000;
        mapTick_ = 0;
        mapMs_ = 0;
        for (size_t i = 0; i < cursors_.size(); i++) {
            cursors_[i] = Cursor();
            cursors_[i].r.open(file_, windows_.data() + i * cap_, cap_, info_.tracks[i].from, info_.tracks[i].to);
            if (const char* why = cursors_[i].advance()) return why;
        }
        return nullptr;
    }
    double msAt(uint32_t tick) const {
        return info_.smpteMs > 0 ? tick * info_.smpteMs
                                 : mapMs_ + (tick - mapTick_) * (tempo_ / 1000.0) / (info_.division & 0x7FFF);
    }
    // The next event a recording takes (or a tempo, applied), at `ms`. False
    // at the end, or on a fault: `why`.
    bool next(Event& e, uint32_t& tick, double& ms, const char*& why) {
        why = nullptr;
        for (;;) {
            Cursor* k = nullptr;
            for (Cursor& c : cursors_) {
                if (!c.done && (!k || c.tick < k->tick)) k = &c;
            }
            if (!k) return false;
            if ((why = decode(k->r, k->running, e))) return false;
            tick = k->tick;
            if (e.end) {
                k->done = true;
            } else if ((why = k->advance())) {
                return false;
            }
            if (!e.status) continue;
            ms = msAt(tick);
            if (e.status == 0xFF && info_.smpteMs <= 0) {
                mapMs_ = ms;
                mapTick_ = tick;
                tempo_ = e.tempo;
            }
            return true;
        }
    }

private:
    Bytes& file_;
    const Info& info_;
    uint32_t cap_ = 0;
    std::vector<uint8_t> windows_;
    std::vector<Cursor> cursors_;
    uint32_t tempo_ = 500000;
    uint32_t mapTick_ = 0;
    double mapMs_ = 0;
};

}  // namespace detail

namespace {

using detail::Cursor;
using detail::Event;
using detail::Merge;

constexpr uint32_t kMaxTracks = 128;

uint32_t toMs(double v) { return static_cast<uint32_t>(lround(v)); }

// The file's structure: each track read on its own, what it holds, the
// metre, the end marker (the file's last), the end. Null, or why not.
const char* scan(Bytes& file, Info& info, bool toEdit) {
    info = Info();
    uint8_t window[32], trackWindow[256];
    Reader r;
    r.open(file, window, sizeof(window), 0, file.size());
    if (r.left() < 14 || r.be(4) != 0x4D546864) return r.failed ? kUnreadable : "not a Standard MIDI file";  // MThd
    uint32_t headerLength = r.be(4);
    if (headerLength < 6) return "not a Standard MIDI file";
    uint32_t format = r.be(2);
    uint32_t tracks = r.be(2);
    uint32_t division = r.be(2);
    r.skip(headerLength - 6);
    if (!r.ok) return "not a Standard MIDI file";
    if (format > 1) return "only type 0 and 1 files";
    if (division == 0) return "no time division";
    // Milliseconds per tick at a tempo, or fixed for SMPTE time.
    info.division = division;
    if (division & 0x8000) {
        int fps = -static_cast<int8_t>(division >> 8);
        double rate = fps == 29 ? 29.97 : fps;
        uint32_t perFrame = division & 0xFF;
        if (rate <= 0 || perFrame == 0) return "bad SMPTE time division";
        info.smpteMs = 1000.0 / (rate * perFrame);
    }
    for (uint32_t t = 0; t < tracks && r.left() >= 8; t++) {
        // Chunks other than tracks are skipped, as the format asks.
        uint32_t id = r.be(4);
        uint32_t length = r.be(4);
        if (!r.ok || length > r.left()) return r.failed ? kUnreadable : "truncated file";
        uint32_t from = file.size() - r.left();
        r.skip(length);
        if (id != 0x4D54726B) {  // MTrk
            t--;
            continue;
        }
        Cursor track;
        track.r.open(file, trackWindow, sizeof(trackWindow), from, from + length);
        Event e;
        while (true) {
            if (const char* why = track.advance()) return why;
            if (track.done) break;
            if (const char* why = detail::decode(track.r, track.running, e)) return why;
            if (e.end) break;
            if (e.beats && !info.beats) info.beats = e.beats;
            if (e.marker) {
                info.marked = true;
                info.markTick = track.tick;
            }
            if (e.status == 0x90 && e.b) info.notes++;
            if (e.status == 0xB0 && e.a < 120) info.ccs++;
            if (e.status == 0xE0) info.bends++;
            if (toEdit && info.notes > kMaxNotes) return "more than 1536 notes";
            if (toEdit && info.ccs > kMaxCcs) return "more than 1024 controller points";
            if (toEdit && info.bends > kMaxBends) return "more than 1024 pitch bend points";
        }
        info.endTick = std::max(info.endTick, track.tick);
        if (info.tracks.size() >= kMaxTracks) return "more than 128 tracks";
        if (info.tracks.empty()) info.tracks.reserve(std::min(tracks, kMaxTracks));
        info.tracks.push_back({from, from + length});
    }
    return r.ok ? nullptr : r.failed ? kUnreadable : "truncated file";
}

float bpmOf(uint32_t tempo) {
    double bpm = 60000000.0 / tempo;
    return static_cast<float>(bpm < kMinBpm ? kMinBpm : bpm > kMaxBpm ? kMaxBpm : bpm);
}

uint8_t beatsOf(int beats) { return static_cast<uint8_t>(beats > 16 ? 16 : beats); }

// A file in memory.
class Text : public Bytes {
public:
    explicit Text(std::string_view data) : data_(data) {}
    uint32_t size() const override { return static_cast<uint32_t>(data_.size()); }
    size_t read(uint32_t at, uint8_t* buf, size_t n) override {
        if (at >= data_.size()) return 0;
        n = std::min<size_t>(n, data_.size() - at);
        memcpy(buf, data_.data() + at, n);
        return n;
    }

private:
    std::string_view data_;
};

}  // namespace

const char* read(std::string_view data, Clip& clip) {
    Text text(data);
    return read(text, clip);
}

const char* read(Bytes& file, Clip& clip) {
    if (file.size() > kMaxFile) return "file too large";
    Info info;
    if (const char* why = scan(file, info, true)) return why;

    Clip c;
    c.notes.reserve(info.notes);
    c.bends.reserve(info.bends);
    c.ccs.reserve(info.ccs);
    uint32_t open[128];  // index in c.notes + 1, 0 if none
    for (auto& o : open) o = 0;
    auto close = [&](uint8_t n, uint32_t at) {
        if (!open[n]) return;
        Note& note = c.notes[open[n] - 1];
        note.d = at > note.t ? at - note.t : 1;
        open[n] = 0;
    };
    // The marker's time, once the tempo map is known up to it.
    double markMs = -1;
    uint32_t firstTempo = 0;

    Merge merge(file, info);
    if (const char* why = merge.restart()) return why;
    Event e;
    uint32_t tick = 0;
    double now = 0;
    const char* fault = nullptr;
    double markSoFar = merge.msAt(info.markTick);
    while (merge.next(e, tick, now, fault)) {
        // What came before this event decides the marker's time.
        if (info.marked && markMs < 0 && tick > info.markTick) markMs = markSoFar;
        markSoFar = merge.msAt(info.markTick);
        if (now > kMaxLength) return "longer than 4 hours";
        uint32_t at = toMs(now);
        switch (e.status) {
            case 0xFF:
                if (!firstTempo) firstTempo = e.tempo;
                break;
            case 0x90:
                close(e.a, at);
                if (e.b) {
                    Note note;
                    note.t = at;
                    note.n = e.a;
                    note.v = e.b;
                    c.notes.push_back(note);
                    open[e.a] = static_cast<uint32_t>(c.notes.size());
                }
                break;
            case 0x80:
                close(e.a, at);
                break;
            case 0xB0:
                if (e.a < 120) {
                    CcPoint p;
                    p.t = at;
                    p.c = e.a;
                    p.v = e.b;
                    c.ccs.push_back(p);
                    break;
                }
                for (uint8_t n = 0; n < 128; n++) close(n, at);
                break;
            case 0xE0: {
                BendPoint b;
                b.t = at;
                b.v = static_cast<int16_t>((e.b << 7 | e.a) - 8192);
                c.bends.push_back(b);
                break;
            }
            default:
                break;
        }
    }
    if (fault) return fault;
    double endMs = merge.msAt(info.endTick);
    if (endMs > kMaxLength) return "longer than 4 hours";
    uint32_t end = toMs(endMs);
    for (uint8_t n = 0; n < 128; n++) close(n, end);
    if (info.marked) {
        end = toMs(markMs < 0 ? merge.msAt(info.markTick) : markMs);
    } else {
        for (const Note& n : c.notes) end = std::max(end, n.t + n.d);
        for (const BendPoint& b : c.bends) end = std::max(end, b.t);
        for (const CcPoint& p : c.ccs) end = std::max(end, p.t);
    }
    c.length = end;
    if (firstTempo) c.bpm = bpmOf(firstTempo);
    if (info.beats) c.beats = beatsOf(info.beats);
    c.sort();
    clip = std::move(c);
    return nullptr;
}

const char* check(Bytes& file, Info& info) {
    if (file.size() > kMaxPlayedFile) return "file too large: at most 256 KB";
    if (const char* why = scan(file, info, false)) return why;
    Merge merge(file, info);
    if (const char* why = merge.restart()) return why;
    // As read(), without keeping the notes: their starts only.
    uint32_t open[128] = {};
    uint32_t last = 0;
    auto close = [&](uint8_t n, uint32_t at) {
        if (open[n]) last = std::max(last, std::max(at, open[n]));  // at least a millisecond long
        open[n] = 0;
    };
    double markMs = -1;
    uint32_t firstTempo = 0;
    std::vector<Info::First> firsts;
    bool seen[128] = {};
    bool bent = false;
    uint32_t groupAt = 0, group = 0;
    Event e;
    uint32_t tick = 0;
    double now = 0;
    const char* fault = nullptr;
    double markSoFar = merge.msAt(info.markTick);
    while (merge.next(e, tick, now, fault)) {
        if (info.marked && markMs < 0 && tick > info.markTick) markMs = markSoFar;
        markSoFar = merge.msAt(info.markTick);
        if (now > kMaxLength) return "longer than 4 hours";
        uint32_t at = toMs(now);
        if (at != groupAt) group = 0;
        groupAt = at;
        // Stream holds a millisecond's events at once.
        if (++group > kMaxAtOnce) return "more than 1000 events at one time";
        if (e.status == 0xFF) {
            if (!firstTempo) firstTempo = e.tempo;
        } else if (e.status == 0x90 || e.status == 0x80) {
            close(e.a, at);
            if (e.status == 0x90 && e.b) open[e.a] = at + 1;
        } else if (e.status == 0xB0 && e.a >= 120) {
            for (uint8_t n = 0; n < 128; n++) close(n, at);
        } else {
            last = std::max(last, at);
            if (e.status == 0xE0) {
                if (!bent) info.bendAtStart = at == 0;
                bent = true;
            } else if (!seen[e.a]) {
                seen[e.a] = true;
                firsts.push_back({at, e.a, e.b});
            }
        }
    }
    if (fault) return fault;
    double endMs = merge.msAt(info.endTick);
    if (endMs > kMaxLength) return "longer than 4 hours";
    info.endMs = toMs(endMs);
    for (uint8_t n = 0; n < 128; n++) close(n, info.endMs);
    info.length = info.marked ? toMs(markMs < 0 ? merge.msAt(info.markTick) : markMs) : std::max(info.endMs, last);
    for (const Info::First& f : firsts) {
        if (f.t > 0 && f.t < info.length) info.firsts.push_back(f);
    }
    if (firstTempo) info.bpm = bpmOf(firstTempo);
    info.beats = info.beats ? beatsOf(info.beats) : 4;
    return nullptr;
}

// Played from the file.

Stream::Stream(std::shared_ptr<Bytes> file, const Info& info)
    : file_(std::move(file)), info_(info), merge_(new Merge(*file_, info_)) {
    restart();
}

Stream::~Stream() = default;

void Stream::restart() {
    memset(open_, 0, sizeof(open_));
    group_.clear();
    at_ = 0;
    carry_.clear();
    first_ = true;
    done_ = false;
    over_ = false;
    ahead_ = ReplayEvent{};
    failed_ = merge_->restart() != nullptr;
    last_ = false;
    pull();
}

// The merge's next event; at the end of the file, one that ends what sounds.
void Stream::pull() {
    if (last_) {
        over_ = true;
        return;
    }
    Event e;
    uint32_t tick;
    double ms;
    const char* why = nullptr;
    do {
        if (failed_ || !merge_->next(e, tick, ms, why)) {
            if (why) failed_ = true;
            // Unreadable from here: what sounds ends where it is.
            ahead_ = {failed_ ? ahead_.t : info_.endMs, 0, 0xB0, 123, 0};
            last_ = true;
            return;
        }
    } while (e.status == 0xFF);
    ahead_ = {toMs(ms), 0, e.status, e.a, e.b};
}

void Stream::close(uint8_t n, uint32_t t) {
    if (!open_[n]) return;
    if (t > open_[n] - 1) {
        group_.push_back({t, 0, 0x80, n, 0});
    } else {
        carry_.push_back(n);  // a millisecond long at least
    }
    open_[n] = 0;
}

// The events of the next millisecond that has any, in replay's order.
void Stream::fill() {
    group_.clear();
    at_ = 0;
    while (group_.empty() && !done_) {
        uint32_t t = over_ ? UINT32_MAX : ahead_.t;
        if (!carry_.empty()) t = std::min(t, carryAt_);
        if (first_) t = 0;
        if (t >= info_.length) {
            // What is held past the end ends there.
            for (uint8_t n : carry_) group_.push_back({info_.length, 0, 0x80, n, 0});
            carry_.clear();
            for (uint8_t n = 0; n < 128; n++) {
                if (open_[n]) group_.push_back({info_.length, 0, 0x80, n, 0});
                open_[n] = 0;
            }
            done_ = true;
            return;
        }
        if (!carry_.empty() && carryAt_ == t) {
            for (uint8_t n : carry_) group_.push_back({t, 0, 0x80, n, 0});
            carry_.clear();
        }
        // The bend at the start of each pass: the centre unless a point is there.
        if (first_ && info_.bends && !info_.bendAtStart) group_.push_back({0, 1, 0xE0, 0, 64});
        while (!over_ && ahead_.t == t) {
            const ReplayEvent e = ahead_;
            if (e.status == 0x80 || e.status == 0x90) {
                close(e.a, t);
                if (e.status == 0x90 && e.b) {
                    open_[e.a] = t + 1;
                    group_.push_back({t, 2, 0x90, e.a, e.b});
                }
            } else if (e.status == 0xB0 && e.a >= 120) {
                for (uint8_t n = 0; n < 128; n++) close(n, t);
            } else {
                group_.push_back({t, 1, e.status, e.a, e.b});
            }
            pull();
        }
        if (!carry_.empty()) carryAt_ = t + 1;
        // Each controller starts at its first point's value.
        if (first_) {
            for (const Info::First& f : info_.firsts) group_.push_back({0, 1, 0xB0, f.c, f.v});
        }
        first_ = false;
        auto rank = [](const ReplayEvent& e) {
            return e.order == 0 ? 0 : e.status == 0xE0 ? 1 : e.order == 1 ? 2 : 3 + e.a;
        };
        stableSort(group_.begin(), group_.end(),
                   [&](const ReplayEvent& x, const ReplayEvent& y) { return rank(x) < rank(y); });
    }
}

bool Stream::next(ReplayEvent& e) {
    if (at_ >= group_.size()) fill();
    if (at_ >= group_.size()) return false;
    e = group_[at_++];
    return true;
}

}  // namespace smf
}  // namespace photophonique
