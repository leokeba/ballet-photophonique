// Recordings too long for the memory, played from their files
// (docs/DESIGN.md section 5.6): the same events as from the memory, what
// they refuse, and their nodes' parts.
#pragma once

#include <algorithm>
#include <random>
#include <string>
#include <vector>

#include "parts_cases.h"

namespace {

using photophonique::ReplayEvent;

void vlq(std::string& s, uint32_t v) {
    std::string b(1, static_cast<char>(v & 0x7F));
    while (v >>= 7) b.insert(b.begin(), static_cast<char>(0x80 | (v & 0x7F)));
    s += b;
}

// A file as anything may write one: several tracks and channels, running
// status, tempo changes, notes over themselves, ends missing.
std::string randomFile(std::mt19937& g) {
    auto pick = [&g](int n) { return static_cast<int>(g() % static_cast<unsigned>(n)); };
    int tracks = 1 + pick(pick(4) ? 5 : 40);
    int scale = pick(3) ? 200 : 4;  // some have everything at a few times
    bool smpte = !pick(5);
    std::string head = bytes({0, 1, 0, tracks});
    head += smpte ? bytes({0xE7, 40}) : bytes({pick(2) ? 1 : 0, 96});
    std::string out = chunk("MThd", head);
    for (int t = 0; t < tracks; t++) {
        std::string s;
        int running = -1;
        if (!pick(4)) s += bytes({0, 0xFF, 0x03, 5}) + "piano";
        for (int i = pick(60); i > 0; i--) {
            vlq(s, pick(3) ? static_cast<uint32_t>(pick(scale)) : 0);
            int kind = pick(20), st, a, b;
            if (kind == 0) {
                s += bytes({0xFF, 0x51, 3, pick(12), pick(256), 1 + pick(255)});
                running = -1;
                continue;
            }
            if (kind == 1 && !pick(4)) {
                s += bytes({0xFF, 0x06, 3}) + "end";
                running = -1;
                continue;
            }
            if (kind == 2) {
                s += bytes({0xF0, 3, 1, 2, 0xF7});
                running = -1;
                continue;
            }
            if (kind < 10) st = 0x90, a = 60 + pick(5), b = pick(3) ? 1 + pick(127) : 0;
            else if (kind < 14) st = 0x80, a = 60 + pick(5), b = 0;
            else if (kind < 16) st = 0xE0, a = pick(128), b = pick(128);
            else if (kind < 19) st = 0xB0, a = pick(6) + 18, b = pick(128);
            else st = 0xB0, a = pick(2) ? 120 : 123, b = 0;
            st |= pick(3) ? 0 : pick(16);
            if (st != running) s += bytes({st});
            running = st;
            s += bytes({a, b});
        }
        if (pick(5)) {
            vlq(s, static_cast<uint32_t>(pick(scale)));
            s += bytes({0xFF, 0x2F, 0});
        }
        out += chunk("MTrk", s);
        if (!pick(6)) out += chunk("XFIH", "other");
    }
    return out;
}

// Notes that end together end in either order.
std::vector<uint64_t> listed(std::vector<ReplayEvent> v) {
    std::stable_sort(v.begin(), v.end(), [](const ReplayEvent& x, const ReplayEvent& y) {
        if (x.t != y.t) return x.t < y.t;
        if (x.order != y.order) return x.order < y.order;
        return x.order == 0 && x.a < y.a;
    });
    std::vector<uint64_t> out;
    for (const ReplayEvent& e : v) {
        out.push_back(static_cast<uint64_t>(e.t) << 32 | static_cast<uint64_t>(e.status) << 16 |
                      static_cast<uint64_t>(e.a) << 8 | e.b);
    }
    return out;
}

std::vector<ReplayEvent> all(photophonique::ReplayReader& r) {
    std::vector<ReplayEvent> v;
    ReplayEvent e;
    while (r.next(e)) v.push_back(e);
    return v;
}

// Notes on C4 to G4 end to end, a controller and a bend here and there, in
// four tracks: more notes than the memory takes.
std::string longFile(int notes) {
    std::string out = chunk("MThd", bytes({0, 1, 0, 4, 0x01, 0xF4}));  // 500 a quarter: 1 ms at 120
    std::string tracks[4];
    uint32_t at[4] = {};
    auto put = [&](int k, uint32_t t, std::initializer_list<int> b) {
        vlq(tracks[k], t - at[k]);
        at[k] = t;
        tracks[k] += bytes(b);
    };
    for (int i = 0; i < notes; i++) {
        uint32_t t = static_cast<uint32_t>(i) * 20;
        int k = i % 3;
        put(k, t, {0x90, 60 + i % 5, 1 + i % 127});
        put(k, t + 15, {0x80, 60 + i % 5, 0});
        if (i % 4 == 0) put(3, t, {0xB0, 20, i / 4 % 128});
        if (i % 50 == 7) put(3, t + 3, {0xE0, i % 128, i % 100});
    }
    for (std::string& t : tracks) out += chunk("MTrk", t + bytes({5, 0xFF, 0x2F, 0}));
    return out;
}

}  // namespace

TEST(long_the_file_plays_as_the_memory_does) {
    std::mt19937 g(5);
    int played = 0;
    size_t events = 0;
    for (int i = 0; i < 4000; i++) {
        std::string file = randomFile(g);
        RecRig r;
        r.files.files["x"] = file;
        r.rec.begin();
        Clip clip;
        const char* no = smf::read(file, clip);
        smf::Info info;
        std::shared_ptr<smf::Bytes> open(r.files.open("x"));
        const char* why = smf::check(*open, info);
        CHECK_EQ(std::string(why ? why : ""), std::string(no ? no : ""));
        if (why) continue;
        CHECK_EQ(info.length, clip.length);
        CHECK(near(info.bpm, clip.bpm, 0));
        CHECK_EQ(info.beats, static_cast<int>(clip.beats));
        CHECK_EQ(info.notes, static_cast<uint32_t>(clip.notes.size()));
        if (!clip.length) continue;
        CHECK(r.rec.choose("x").isOk());
        CHECK(!r.rec.playOnly());
        std::vector<uint64_t> memory = listed(r.rec.events());
        smf::Stream stream(open, info);
        CHECK(listed(all(stream)) == memory);
        CHECK(!stream.failed());
        stream.restart();
        CHECK(listed(all(stream)) == memory);
        played++;
        events += memory.size();
    }
    CHECK(played > 3000);
    CHECK(events > 100000);
}

TEST(long_recordings_play_from_their_file) {
    // The same music twice: as long as the memory takes, and longer.
    RecRig a, b;
    std::string file = longFile(3000);
    CHECK(b.store("Show", file).isOk());
    CHECK(b.rec.choose("Show").isOk());
    CHECK(b.rec.playOnly());
    CHECK_EQ(b.get("/recorder/playOnly").body, "true");
    CHECK_EQ(b.get("/recorder/contents").body, "\"3000 notes, 60 bend points, 750 controller points\"");
    CHECK_EQ(b.get("/recorder/notes").body, "[]");
    CHECK_EQ(b.rec.clip().length, 60000u);
    CHECK(a.store("Show", longFile(1500)).isOk());
    CHECK(a.rec.choose("Show").isOk());
    CHECK(!a.rec.playOnly());
    CHECK_EQ(a.call("/recorder/play"), "ok");
    CHECK_EQ(b.call("/recorder/play"), "ok");
    int on = 0;
    for (int i = 0; i < 29900; i++) {
        a.run(1);
        b.run(1);
        for (int o = 0; o < 5; o++) {
            CHECK_EQ(a.out[o].on(), b.out[o].on());
            CHECK(near(a.out[o].frequency(), b.out[o].frequency(), 0.001));
            on += b.out[o].on();
        }
    }
    CHECK(on > 8000);
    b.run(30200);
    CHECK_EQ(b.get("/recorder/state").body, "\"stopped\"");
    for (int o = 0; o < 5; o++) CHECK(!b.out[o].on());
}

TEST(long_recordings_loop) {
    RecRig r;
    CHECK(r.store("Show", longFile(1600)).isOk());
    CHECK(r.rec.choose("Show").isOk());
    CHECK_EQ(r.call("/recorder/loop", "true"), "ok");
    CHECK_EQ(r.call("/recorder/play"), "ok");
    // Each pass is 32 s; C4 sounds at its start, for 15 ms.
    r.run(5);
    CHECK(r.sounds(1));
    r.run(31992);
    CHECK(!r.sounds(1));
    r.run(10);
    CHECK(r.sounds(1));
    r.run(64000);
    CHECK(r.sounds(1));
    CHECK_EQ(r.get("/recorder/state").body, "\"playing\"");
}

TEST(long_recordings_are_not_changed_here) {
    RecRig r;
    std::string file = longFile(2000);
    CHECK(r.store("Show", file).isOk());
    CHECK(r.rec.choose("Show").isOk());
    CHECK(r.call("/recorder/edit", R"({"add": [{"t": 0, "d": 9, "n": 60}]})").find("too long to change here") != std::string::npos);
    CHECK(r.call("/recorder/quantize", R"({"grid": 1})") != "ok");
    CHECK(r.call("/recorder/length", "500") != "ok");
    CHECK(r.call("/recorder/bpm", "90") != "ok");
    CHECK_EQ(r.call("/recorder/overdub", "true"), "ok");
    CHECK(r.call("/recorder/record") != "ok");
    CHECK_EQ(r.get("/recorder/state").body, "\"stopped\"");
    r.run(10000);
    CHECK(r.files.files["Show"] == file);
    // A new take is another recording, in memory, and this one is back if
    // nothing is played.
    CHECK_EQ(r.call("/recorder/overdub", "false"), "ok");
    CHECK_EQ(r.call("/recorder/record"), "ok");
    CHECK(!r.rec.playOnly());
    CHECK_EQ(r.call("/recorder/stop"), "ok");
    CHECK_EQ(r.get("/recorder/recording").body, "\"Show\"");
    CHECK(r.rec.playOnly());
    r.run(10000);
    CHECK(r.files.files["Show"] == file);
}

TEST(long_recordings_files) {
    RecRig r;
    std::string file = longFile(2000);
    CHECK(r.store("Show", file).isOk());
    CHECK(r.rec.choose("Show").isOk());
    // Renamed, though it is open; not while it plays.
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.run(100);
    CHECK(r.call("/recorder/recordings/Show/rename", "\"Other\"") != "ok");
    CHECK_EQ(r.get("/recorder/state").body, "\"playing\"");
    CHECK_EQ(r.call("/recorder/stop"), "ok");
    CHECK_EQ(r.call("/recorder/recordings/Show/rename", "\"Other\""), "ok");
    CHECK_EQ(r.get("/recorder/recording").body, "\"Other\"");
    CHECK(r.rec.playOnly());
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.run(5);
    CHECK(r.sounds(1));
    // Refused files leave it, and what it plays.
    CHECK(!r.store("Other", "nonsense").isOk());
    CHECK(!r.store("Other", file.substr(0, file.size() - 40)).isOk());
    CHECK_EQ(r.store("Big", std::string(photophonique::kMaxPlayedFile + 1, 'x')).status, tesser::Status::TooLarge);
    CHECK_EQ(r.get("/recorder/state").body, "\"playing\"");
    CHECK(r.files.files["Other"] == file);
    // Replaced by a short one, then a long one, while it is the current one.
    CHECK(r.store("Other", smf::write(sampleClip())).isOk());
    CHECK(!r.rec.playOnly());
    CHECK_EQ(r.rec.clip().notes.size(), 3u);
    CHECK_EQ(r.get("/recorder/state").body, "\"stopped\"");
    CHECK(r.store("Other", longFile(2500)).isOk());
    CHECK(r.rec.playOnly());
    CHECK_EQ(r.rec.clip().length, 50000u);
    // Another, and back; removed while it plays.
    CHECK_EQ(r.call("/recorder/new", "\"Short\""), "ok");
    CHECK(!r.rec.playOnly());
    CHECK_EQ(r.call("/recorder/recording", "\"Other\""), "ok");
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.run(5);
    CHECK_EQ(r.call("/recorder/recordings/Other/delete"), "ok");
    CHECK(!r.rec.playOnly());
    CHECK(!r.sounds(1));
    CHECK_EQ(r.files.files.count("Other"), 0u);
}

TEST(long_recording_that_cant_be_read_any_further) {
    RecRig r;
    CHECK(r.store("Show", longFile(2000)).isOk());
    CHECK(r.rec.choose("Show").isOk());
    r.files.unreadableFrom = 3000;
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.run(39000);
    for (int o = 0; o < 5; o++) CHECK(!r.out[o].on());
    CHECK_EQ(r.get("/recorder/state").body, "\"playing\"");
    r.run(1500);
    CHECK_EQ(r.get("/recorder/state").body, "\"stopped\"");
}

TEST(long_too_many_events_at_one_time) {
    std::string t;
    for (int i = 0; i < 1001; i++) t += bytes({0, 0xB0, 20, i % 128});
    smf::Info info;
    FakeFiles files;
    files.files["x"] = chunk("MThd", bytes({0, 0, 0, 1, 0, 96})) + chunk("MTrk", t);
    CHECK_EQ(std::string(smf::check(*files.open("x"), info)), "more than 1000 events at one time");
}

TEST(long_recordings_have_parts) {
    PartsRig r;
    CHECK_EQ(r.call("/midi/cc/mappings", R"([{"cc": 20, "slot": 2, "path": "/motor/speed", "max": 127}])"), "ok");
    r.midi.outputs[63] = 0;
    CHECK(r.store("Show", longFile(1536)).isOk());
    CHECK(r.rec.choose("Show").isOk());
    CHECK(!r.rec.playOnly());
    std::string one = render(r, 1), two = render(r, 2);
    // A note more, which nothing plays: the same lines, from the file.
    std::string file = longFile(1536);
    CHECK(r.store("Longer", chunk("MThd", bytes({0, 1, 0, 5, 0x01, 0xF4})) + file.substr(14) +
                                chunk("MTrk", bytes({0, 0x90, 100, 1, 5, 0x80, 100, 0})))
              .isOk());
    CHECK(r.rec.choose("Longer").isOk());
    CHECK(r.rec.playOnly());
    CHECK(render(r, 1) == one);
    CHECK(render(r, 2) == two);
    CHECK(one.size() > 40000);
    // Sent, and played in time from both files.
    r.ready();
    CHECK_EQ(r.call("/recorder/play"), "ok");
    int together = 0;
    r.watch = [&] { together += r.node[1].out[0].on(); };
    r.go(3000);
    CHECK_EQ(r.part(1), "\"playing\"");
    CHECK(near(together, 27 * 15, 16));
    CHECK_EQ(r.node[0].value("/part/missed"), "0");
    CHECK_EQ(r.call("/recorder/stop"), "ok");
    r.go(50);
    CHECK_EQ(r.node[1].value("/part/state"), "\"idle\"");
}

TEST(long_files_have_a_version) {
    RecRig r;
    CHECK(r.store("Short", longFile(100)).isOk());
    CHECK(r.store("Show", longFile(1600)).isOk());
    CHECK(r.rec.choose("Show").isOk());
    const uint32_t first = r.rec.version();
    CHECK(first != 0);
    CHECK_EQ(r.get("/recorder/version").body, std::to_string(first));
    // Another file of the same size: a page knows to read it again.
    std::string other = longFile(1600);
    other[other.size() - 9] = static_cast<char>(other[other.size() - 9] ^ 1);
    CHECK(r.store("Show", other).isOk());
    CHECK(r.rec.version() != 0 && r.rec.version() != first);
    CHECK(r.rec.choose("Short").isOk());
    CHECK_EQ(r.rec.version(), 0u);
}
