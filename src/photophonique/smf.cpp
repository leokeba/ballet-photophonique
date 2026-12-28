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

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;

    size_t left() const { return static_cast<size_t>(end - p); }
    uint8_t byte() {
        if (p >= end) {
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
        } else {
            p += n;
        }
    }
};

// A file's tracks are merged as they are read, a cursor in each, rather than
// gathered into one list and sorted: a list of every event took up to 64 KB
// in one block before the limits were checked, more than a board without
// PSRAM has free, and a failed allocation aborts (no exceptions).
constexpr uint32_t kMaxTracks = 128;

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
const char* decode(Reader& tr, uint8_t& running, Event& e) {
    e = Event();
    uint8_t s = tr.p < tr.end ? *tr.p : 0;
    if (s & 0x80) {
        tr.byte();
    } else {
        if (!running) return "data without a status";
        s = running;
    }
    if (s == 0xFF) {
        uint8_t type = tr.byte();
        uint32_t len = tr.vlq();
        const uint8_t* body = tr.p;
        tr.skip(len);
        if (!tr.ok) return "truncated track";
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
        return tr.ok ? nullptr : "truncated track";
    }
    if (s >= 0xF0) return "unexpected system message";
    running = s;
    uint8_t a = tr.byte() & 0x7F;
    uint8_t b = 0;
    uint8_t kind = s & 0xF0;
    if (kind != 0xC0 && kind != 0xD0) b = tr.byte() & 0x7F;
    if (!tr.ok) return "truncated track";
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
        if (delta > 0x0FFFFFFF - tick) return "file too long";
        tick += delta;
        return nullptr;
    }
};

}  // namespace

const char* read(std::string_view data, Clip& clip) {
    if (data.size() > kMaxFile) return "file too large";
    Reader r{reinterpret_cast<const uint8_t*>(data.data()), reinterpret_cast<const uint8_t*>(data.data()) + data.size()};
    if (r.left() < 14 || data.substr(0, 4) != "MThd") return "not a Standard MIDI file";
    r.skip(4);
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
    double smpteMs = 0;
    if (division & 0x8000) {
        int fps = -static_cast<int8_t>(division >> 8);
        double rate = fps == 29 ? 29.97 : fps;
        uint32_t perFrame = division & 0xFF;
        if (rate <= 0 || perFrame == 0) return "bad SMPTE time division";
        smpteMs = 1000.0 / (rate * perFrame);
    }

    // First, each track on its own: its structure, what it holds against the
    // limits, the metre, the end marker (the file's last), the end.
    std::vector<Cursor> cursors;
    size_t notes = 0, bends = 0, ccs = 0;
    uint32_t endTick = 0;
    int beats = 0;
    bool marked = false;
    uint32_t markTick = 0;
    for (uint32_t t = 0; t < tracks && r.left() >= 8; t++) {
        // Chunks other than tracks are skipped, as the format asks.
        const uint8_t* id = r.p;
        r.skip(4);
        uint32_t length = r.be(4);
        if (!r.ok || length > r.left()) return "truncated file";
        if (id[0] != 'M' || id[1] != 'T' || id[2] != 'r' || id[3] != 'k') {
            r.skip(length);
            t--;
            continue;
        }
        Cursor track;
        track.r = Reader{r.p, r.p + length};
        r.skip(length);
        Cursor scan = track;
        Event e;
        while (true) {
            if (const char* why = scan.advance()) return why;
            if (scan.done) break;
            if (const char* why = decode(scan.r, scan.running, e)) return why;
            if (e.end) break;
            if (e.beats && !beats) beats = e.beats;
            if (e.marker) {
                marked = true;
                markTick = scan.tick;
            }
            if (e.status == 0x90 && e.b && ++notes > kMaxNotes) return "more than 1536 notes";
            if (e.status == 0xB0 && e.a < 120 && ++ccs > kMaxCcs) return "more than 1024 controller points";
            if (e.status == 0xE0 && ++bends > kMaxBends) return "more than 1024 pitch bend points";
        }
        endTick = std::max(endTick, scan.tick);
        if (cursors.size() >= kMaxTracks) return "more than 128 tracks";
        if (cursors.empty()) cursors.reserve(std::min(tracks, kMaxTracks));
        cursors.push_back(track);
    }
    if (!r.ok) return "truncated file";

    // Ticks to milliseconds through the tempo map.
    uint32_t tempo = 500000;
    uint32_t firstTempo = 0;
    uint32_t mapTick = 0;
    double mapMs = 0;
    auto ms = [&](uint32_t tick) {
        double v = smpteMs > 0 ? tick * smpteMs : mapMs + (tick - mapTick) * (tempo / 1000.0) / (division & 0x7FFF);
        return v;
    };
    auto toMs = [](double v) { return static_cast<uint32_t>(lround(v)); };

    Clip c;
    c.notes.reserve(notes);
    c.bends.reserve(bends);
    c.ccs.reserve(ccs);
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

    // Then the tracks merged in time, the earlier track first at one tick.
    for (Cursor& k : cursors) {
        if (const char* why = k.advance()) return why;
    }
    while (true) {
        Cursor* next = nullptr;
        for (Cursor& k : cursors) {
            if (!k.done && (!next || k.tick < next->tick)) next = &k;
        }
        if (!next) break;
        if (marked && markMs < 0 && next->tick > markTick) markMs = ms(markTick);
        Event e;
        if (const char* why = decode(next->r, next->running, e)) return why;
        const uint32_t tick = next->tick;
        if (e.end) {
            next->done = true;
        } else if (const char* why = next->advance()) {
            return why;
        }
        if (!e.status) continue;
        double now = ms(tick);
        if (now > kMaxLength) return "longer than 4 hours";
        uint32_t at = toMs(now);
        switch (e.status) {
            case 0xFF:
                if (smpteMs == 0) {
                    mapMs = now;
                    mapTick = tick;
                    tempo = e.tempo;
                }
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
    double endMs = ms(endTick);
    if (endMs > kMaxLength) return "longer than 4 hours";
    uint32_t end = toMs(endMs);
    for (uint8_t n = 0; n < 128; n++) close(n, end);
    if (marked) {
        end = toMs(markMs < 0 ? ms(markTick) : markMs);
    } else {
        for (const Note& n : c.notes) end = std::max(end, n.t + n.d);
        for (const BendPoint& b : c.bends) end = std::max(end, b.t);
        for (const CcPoint& p : c.ccs) end = std::max(end, p.t);
    }
    c.length = end;
    if (firstTempo) {
        double bpm = 60000000.0 / firstTempo;
        c.bpm = static_cast<float>(bpm < kMinBpm ? kMinBpm : bpm > kMaxBpm ? kMaxBpm : bpm);
    }
    if (beats) c.beats = static_cast<uint8_t>(beats > 16 ? 16 : beats);
    c.sort();
    clip = std::move(c);
    return nullptr;
}

}  // namespace smf
}  // namespace photophonique
