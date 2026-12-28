// Playing in time on several controllers (docs/DESIGN.md section 5.8): a
// master sending two nodes their parts of a recording and starting them
// together. The nodes are TesserKIT devices on its fake platform, with its
// Files, NetworkClock and Timeline, on an in-memory link.
#pragma once

#include <deque>
#include <memory>
#include <random>
#include <string>

#include "ensemble_cases.h"
#include "fake_platform.h"
#include "photophonique/parts.h"
#include "recorder_cases.h"
#include "tesserkit/files.h"
#include "tesserkit/network_clock.h"
#include "tesserkit/timeline.h"

namespace {

using photophonique::PartRenderer;
using photophonique::Parts;

struct PartNode {
    fake::Platform fake;
    tesser::MemoryStorage storage;
    tesserkit::Device dev{"Node"};
    tesserkit::NetworkClock clock{dev, nullptr};
    tesserkit::Files files{dev};
    tesserkit::Timeline part{dev, "part"};
    FakePwm pwm;
    photophonique::Output out[5] = {{pwm, 0, 1}, {pwm, 1, 2}, {pwm, 2, 3}, {pwm, 3, 4}, {pwm, 4, 5}};
    photophonique::Outputs outputs{out, 5};
    std::unique_ptr<tesser::DatagramEndpoint> link;
    bool cut = false;
    float speed = 0;

    PartNode() {
        fake.install(dev);
        dev.task(false);
        dev.storage(storage);
        clock.reference("this");
        files.root(fake.fs.dir.c_str());
        dev.api().mount("outputs", outputs);
        dev.api().object("motor").value("speed", speed).writeAccess(tesser::Access::User);
        CHECK(dev.begin());
        outputs.begin();
        outputs.trackWriters(dev.api());
    }
    std::string value(const char* path) {
        tesser::Request req;
        req.op = tesser::Op::Get;
        req.path = path;
        req.client.authenticated = true;
        tesser::StringReply reply;
        dev.api().handle(req, reply);
        return reply.body;
    }
};

// The master's clock is not the nodes', and theirs is the network's.
struct PartsTime : photophonique::NetworkTime {
    bool ok = true;
    int64_t offset = 0;  // the master's own time less the network's
    bool synced() override { return ok; }
    uint64_t networkUs(uint64_t us) override { return static_cast<uint64_t>(static_cast<int64_t>(us) - offset); }
    uint64_t localUs(uint64_t us) override { return static_cast<uint64_t>(static_cast<int64_t>(us) + offset); }
};

struct PartsRig : RecRig {
    struct Packet {
        tesser::PeerAddress from, to;
        std::string data;
    };
    std::deque<Packet> wire;
    std::deque<std::function<void()>> steps;  // the uploads'
    uint32_t ms = 1000;                       // the nodes' time, and the network's
    size_t carried = 0;
    Ensemble ensemble;
    PartsTime time;
    Parts parts{api, midi, ensemble, rec, time};
    tesser::PeerAddress masterMac = mac(0x01);
    tesser::DatagramEndpoint link;
    PartNode node[2];

    tesser::DatagramEndpoint::SendFn sender(tesser::PeerAddress from) {
        return [this, from](const tesser::PeerAddress& to, const std::string& m, tesser::Delivery) {
            wire.push_back({from, to, m});
            return true;
        };
    }
    static tesser::PeerAddress macOf(int i) { return mac(static_cast<uint8_t>(0xa1 + i)); }

    PartsRig() : RecRig(false), link(&api, tesser::TransportKind::NowTP, sender(masterMac), [this] { return ms; }) {
        time.offset = 7000000;
        clock.us = ms * 1000ull + 7000000;
        parts.post = [this](std::function<void()> f) {
            steps.push_back(std::move(f));
            return true;
        };
        ensemble.peers(api.object("peers"));
        midi.remote(&ensemble);
        midi.controllers.attach(api);
        api.mount("ensemble", ensemble);
        rec.begin();
        link.mountPeers(api.object("peers"));
        for (int i = 0; i < 2; i++) {
            node[i].fake.core.now = ms;
            attachLink(i);
        }
        CHECK(set("/ensemble/1/device", "\"20500d1b02a1\"").status == tesser::Status::Ok);
        CHECK(set("/ensemble/2/device", "\"20500d1b02a2\"").status == tesser::Status::Ok);
        CHECK(set("/ensemble/timing", "\"preloaded\"").status == tesser::Status::Ok);
        midi.outputs[60] = 11;
        midi.outputs[61] = 12;
        midi.outputs[62] = 21;
        midi.outputs[64] = 1;
        midi.outputs[65] = 11;  // the same output as C4
    }
    void attachLink(int i) {
        PartNode& n = node[i];
        n.link.reset(new tesser::DatagramEndpoint(&n.dev.api(), tesser::TransportKind::NowTP, sender(macOf(i)),
                                                  [this] { return ms; }));
        n.link->setPeerAccess(tesser::Access::Admin);  // an open controller
        link.peerSeen(macOf(i), i ? "right" : "left", n.dev.api().schemaHash());
    }
    void carry() {
        for (int i = 0; i < 2000; i++) {
            link.process();
            for (PartNode& n : node) n.link->process();
            if (!steps.empty()) {
                auto f = std::move(steps.front());
                steps.pop_front();
                f();
            }
            if (wire.empty() && steps.empty()) return;
            while (!wire.empty()) {
                Packet p = std::move(wire.front());
                wire.pop_front();
                carried++;
                PartNode* n = p.from == macOf(0) || p.to == macOf(0) ? &node[0] : &node[1];
                if (n->cut) continue;
                if (p.to == masterMac) {
                    link.receive(p.from, p.data.data(), p.data.size(), true);
                } else {
                    n->link->receive(p.from, p.data.data(), p.data.size(), true);
                }
            }
        }
    }
    // A millisecond of everything, as the tasks would.
    void step() {
        ms++;
        clock.us += 1000;
        rec.poll();
        if (ms % 10 == 0) {
            tesser::Lock lock(api);
            ensemble.tick();
            midi.controllers.tick(ms);
            parts.tick(ms);
        }
        carry();
        for (PartNode& n : node) {
            n.fake.core.now = ms;
            n.dev.loop();
        }
        if (watch) watch();
    }
    std::function<void()> watch;
    void go(uint32_t forMs) {
        for (uint32_t i = 0; i < forMs; i++) step();
    }
    std::string part(int slot) { return get(slot == 1 ? "/ensemble/1/part" : "/ensemble/2/part").body; }
    void record(const char* edit, uint32_t length) {
        CHECK_EQ(call("/recorder/new", "\"show\""), "ok");
        CHECK_EQ(call("/recorder/edit", edit), "ok");
        CHECK_EQ(call("/recorder/length", std::to_string(length)), "ok");
    }
    void ready() {
        for (int i = 0; i < 20000 && (part(1) != "\"ready\"" || part(2) != "\"ready\""); i++) step();
        CHECK_EQ(part(1), "\"ready\"");
        CHECK_EQ(part(2), "\"ready\"");
    }
};

constexpr const char* kTune = R"({"add": [{"t": 0, "d": 400, "n": 60, "v": 127}, {"t": 200, "d": 400, "n": 62},
    {"t": 500, "d": 300, "n": 64}, {"t": 700, "d": 200, "n": 60, "v": 64}]})";

std::string render(PartsRig& r, int slot, size_t slice = 16) {
    PartRenderer p(r.midi, slot, r.rec.reader());
    std::string text;
    while (p.more(r.rec.clip().length, slice, text)) {}
    return text;
}

}  // namespace

TEST(parts_render_what_a_slot_plays) {
    PartsRig r;
    r.record(kTune, 1000);
    CHECK_EQ(render(r, 1),
             "0 /outputs/1 {\"on\":true,\"frequency\":261.62557,\"duty\":100}\n"
             "400 /outputs/1/on false\n"
             "700 /outputs/1 {\"on\":true,\"frequency\":261.62557,\"duty\":50.394}\n"
             "900 /outputs/1/on false\n"
             "1000 /part {}\n");
    CHECK_EQ(render(r, 1, 1), render(r, 1));
    // The master's own notes are in no part; a slot without any has none.
    PartRenderer none(r.midi, 5, r.rec.reader());
    std::string text;
    while (none.more(1000, 16, text)) {}
    CHECK(none.empty());
    CHECK_EQ(text, "1000 /part {}\n");
}

TEST(parts_render_bends_and_mappings) {
    PartsRig r;
    CHECK_EQ(r.call("/midi/cc/mappings", R"([{"cc": 20, "slot": 1, "path": "/motor/speed", "max": 127},
        {"cc": 20, "slot": 1, "path": "/other", "max": 127, "renew": 400},
        {"cc": 20, "slot": 2, "path": "/motor/speed", "max": 127}])"), "ok");
    r.record(R"({"add": [{"t": 0, "d": 100, "n": 60, "v": 127}], "addBends": [{"t": 50, "v": 8191}],
                 "addCcs": [{"t": 30, "c": 20, "v": 64}, {"t": 60, "c": 20, "v": 65}]})",
             200);
    // A bend moves the frequency alone; a controller starts at its first
    // value; one that renews is the master's to write.
    CHECK_EQ(render(r, 1),
             "0 /motor/speed 64\n"
             "0 /outputs/1 {\"on\":true,\"frequency\":261.62557,\"duty\":100}\n"
             "50 /outputs/1 {\"frequency\":293.66477}\n"
             "60 /motor/speed 65\n"
             "100 /outputs/1/on false\n"
             "200 /part {}\n");
}

TEST(parts_are_sent_once_and_play_together) {
    PartsRig r;
    r.record(kTune, 1000);
    CHECK_EQ(r.part(1), "\"to send\"");
    r.ready();
    CHECK_EQ(r.part(2), "\"ready\"");
    CHECK_EQ(r.get("/ensemble/3/part").body, "\"\"");
    uint32_t sent = r.ensemble.sent();
    uint32_t asked = r.ms;
    CHECK_EQ(r.call("/recorder/play"), "ok");
    CHECK_EQ(r.part(1), "\"playing\"");
    uint32_t c4 = 0, d4 = 0, e4 = 0;
    r.watch = [&] {
        if (!c4 && r.node[0].out[0].on()) c4 = r.ms - asked;
        if (!d4 && r.node[1].out[0].on()) d4 = r.ms - asked;
        if (!e4 && r.out[0].on()) e4 = r.ms - asked;
    };
    r.go(1100);
    // Each at its millisecond, the start's lead later, the master's own too.
    CHECK(near(c4, Parts::kLeadMs, 1));
    CHECK(near(d4, Parts::kLeadMs + 200, 1));
    CHECK(near(e4, Parts::kLeadMs + 500, 1));
    CHECK_EQ(r.ensemble.sent(), sent + 4);  // each node's loop and play, and nothing it plays
    CHECK(r.node[0].out[0].on());           // the second C4
    r.go(400);
    CHECK(r.rec.state() == Recorder::State::Stopped);
    CHECK(!r.node[0].out[0].on());
    CHECK_EQ(r.part(1), "\"ready\"");
    // Again, without sending them again; nor after an edit undone.
    uint64_t crc = std::stoull(r.node[0].value("/part/crc"));
    CHECK(crc != 0);
    uint32_t id = r.rec.clip().notes[0].id;
    CHECK_EQ(r.call("/recorder/edit", "{\"set\": [{\"id\": " + std::to_string(id) + ", \"v\": 90}]}"), "ok");
    CHECK_EQ(r.part(1), "\"to send\"");
    r.ready();
    CHECK(std::stoull(r.node[0].value("/part/crc")) != crc);
}

TEST(parts_play_without_the_master) {
    PartsRig r;
    r.record(kTune, 1000);
    r.ready();
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(100);
    r.node[0].cut = true;  // before its first note
    r.go(300);
    CHECK(r.node[0].out[0].on());
    r.go(320);
    CHECK(!r.node[0].out[0].on());
    r.go(350);
    CHECK(r.node[0].out[0].on());
}

TEST(parts_stop_at_once) {
    PartsRig r;
    r.record(kTune, 1000);
    r.ready();
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(550);
    CHECK(r.node[0].out[0].on());
    CHECK(r.node[1].out[0].on());
    CHECK_EQ(r.call("/recorder/stop"), "ok");
    r.go(30);
    CHECK(!r.node[0].out[0].on());
    CHECK(!r.node[1].out[0].on());
    CHECK_EQ(r.node[0].value("/part/state"), "\"idle\"");
    r.go(1000);
    CHECK(!r.node[0].out[0].on());
    // Before its start: nothing plays, and the position is the start.
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(100);
    CHECK_EQ(r.call("/recorder/stop"), "ok");
    CHECK_EQ(r.get("/recorder/position").body, "0");
    r.go(500);
    CHECK(!r.node[0].out[0].on());
}

TEST(parts_loop_in_step) {
    PartsRig r;
    r.record(kTune, 1000);
    CHECK_EQ(r.call("/recorder/loop", "true"), "ok");
    r.ready();
    CHECK_EQ(r.call("/recorder/play"), "ok");
    uint32_t start = r.ms + Parts::kLeadMs;
    int ons = 0;
    bool was = false;
    uint32_t worst = 0;
    r.watch = [&] {
        bool on = r.node[0].out[0].on();
        if (on && !was) {
            uint32_t at = (r.ms - start) % 1000;
            uint32_t off = at < 350 ? at : at > 950 ? 1000 - at : at > 700 ? at - 700 : 700 - at;
            worst = std::max(worst, off);
            ons++;
        }
        was = on;
        r.time.offset += r.ms % 10 ? 0 : 1;  // the master's crystal, 100 ppm off
    };
    r.go(20250);
    CHECK_EQ(ons, 40);
    CHECK(worst <= 2);
    CHECK_EQ(r.part(1), "\"playing\"");
    // The master followed the network's time, not its own: 2 ms by now.
    CHECK_EQ(r.node[0].value("/part/missed"), "0");
    // Loop off: the pass that plays is the last.
    CHECK_EQ(r.call("/recorder/loop", "false"), "ok");
    r.go(1500);
    CHECK(r.rec.state() == Recorder::State::Stopped);
    CHECK(!r.node[0].out[0].on());
    int before = ons;
    r.go(1500);
    CHECK_EQ(ons, before);
}

TEST(parts_an_edit_while_playing_goes_on_as_played) {
    PartsRig r;
    r.record(kTune, 3000);
    r.ready();
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(350);
    CHECK_EQ(r.part(1), "\"playing\"");
    CHECK_EQ(r.call("/recorder/edit", R"({"add": [{"t": 1000, "d": 500, "n": 61}]})"), "ok");
    r.go(20);
    CHECK(r.part(1) != "\"playing\"");
    CHECK_EQ(r.node[0].value("/part/state"), "\"idle\"");
    CHECK(r.node[0].out[0].on());  // the note it was in goes on
    r.go(100 + 300);
    CHECK(!r.node[0].out[0].on());
    r.go(600);
    CHECK(r.node[0].out[1].on());  // the new note
    // A key moved, too; and the next replay is in time again.
    r.go(3000);
    r.ready();
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(1200);
    r.midi.outputs[61] = 13;
    r.go(400);
    CHECK(r.part(1) != "\"playing\"");
}

TEST(parts_live_notes_play_beside_a_part) {
    PartsRig r;
    r.record(kTune, 1000);
    r.ready();
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(320);
    r.midi.input(0x90, 61, 100);
    r.go(20);
    CHECK(r.node[0].out[1].on());
    CHECK_EQ(r.part(1), "\"playing\"");
    r.midi.input(0x80, 61, 0);
    r.go(20);
    CHECK(!r.node[0].out[1].on());
}

TEST(parts_a_node_back_joins_its_part) {
    PartsRig r;
    r.record(R"({"add": [{"t": 0, "d": 9000, "n": 60}, {"t": 0, "d": 9000, "n": 62}, {"t": 6000, "d": 1000, "n": 61}]})",
             10000);
    r.ready();
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(1000);
    // It gave its master up: part stopped, output released.
    r.node[0].dev.api().writerLost(r.masterMac, tesser::PeerLoss::Silent);
    r.go(100);
    CHECK(!r.node[0].out[0].on());
    r.go(5000);
    CHECK(r.node[0].out[0].on());
    CHECK_EQ(r.part(1), "\"playing\"");
    CHECK_EQ(r.node[0].value("/part/state"), "\"playing\"");
    r.go(500);
    CHECK(r.node[0].out[1].on());
}

TEST(parts_another_masters_part_is_not_played) {
    PartsRig r;
    r.record(kTune, 8000);
    r.ready();
    // Another master sent it another meanwhile.
    {
        tesser::FileTransfer t(r.node[0].dev.api());
        tesser::Client c;
        c.authenticated = true;
        tesser::StringReply reply;
        CHECK(t.openUpload("/part/content", c, 14, reply) == tesser::FileTransfer::Open::Ok);
        CHECK(t.write(reinterpret_cast<const uint8_t*>("9000 /part {}\n"), 14, reply));
        t.finish(reply);
    }
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(4000);
    CHECK_EQ(r.node[0].value("/part/state"), "\"idle\"");
    CHECK(r.part(1) != "\"playing\"");
    CHECK_EQ(r.part(2), "\"playing\"");
}

TEST(parts_a_node_without_its_part_plays_as_sent) {
    PartsRig r;
    r.record(kTune, 1000);
    CHECK_EQ(r.call("/recorder/play"), "ok");  // before they were sent
    r.go(20);
    CHECK(r.node[0].out[0].on());  // and at once
    r.go(1200);
    r.ready();
    // Without the ensemble's time, as sent too.
    r.time.ok = false;
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(20);
    CHECK(r.node[0].out[0].on());
    r.go(1200);
    // Timing back to arrival while it plays in time.
    r.time.ok = true;
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(350);
    CHECK_EQ(r.part(1), "\"playing\"");
    CHECK_EQ(r.call("/ensemble/timing", "\"arrival\""), "ok");
    r.go(20);
    CHECK_EQ(r.part(1), "\"\"");
    CHECK_EQ(r.node[0].value("/part/state"), "\"idle\"");
    CHECK(r.node[0].out[0].on());
    r.go(400);
    CHECK(!r.node[0].out[0].on());
}

TEST(parts_a_slot_that_changes_controller) {
    PartsRig r;
    r.record(kTune, 1000);
    r.ready();
    CHECK_EQ(r.call("/recorder/play"), "ok");
    r.go(350);
    CHECK_EQ(r.call("/ensemble/1/device", "\"\""), "ok");
    r.go(300);
    CHECK_EQ(r.node[0].value("/part/state"), "\"idle\"");
    CHECK_EQ(r.part(1), "\"\"");
}

// One recording of everything, played as sent and in time: the nodes'
// outputs and the mapped value go through the same states, moment by moment.
TEST(parts_play_what_would_have_been_sent) {
    std::mt19937 rng(20261228);
    auto below = [&rng](uint32_t n) { return static_cast<uint32_t>(rng() % n); };
    std::string edit = "{\"add\": [";
    for (int i = 0; i < 150; i++) {
        edit += (i ? "," : "") + std::string("{\"t\":") + std::to_string(below(780) * 5) + ",\"d\":" +
                std::to_string((1 + below(100)) * 5) + ",\"n\":" + std::to_string(60 + below(6)) +
                ",\"v\":" + std::to_string(1 + below(127)) + "}";
    }
    edit += "], \"addBends\": [";
    for (int i = 0; i < 60; i++) {
        edit += (i ? "," : "") + std::string("{\"t\":") + std::to_string(below(780) * 5) +
                ",\"v\":" + std::to_string(static_cast<int>(below(16384)) - 8192) + "}";
    }
    edit += "], \"addCcs\": [";
    for (int i = 0; i < 60; i++) {
        edit += (i ? "," : "") + std::string("{\"t\":") + std::to_string(below(780) * 5) +
                ",\"c\":20,\"v\":" + std::to_string(below(128)) + "}";
    }
    edit += "]}";
    std::vector<std::vector<double>> seen[2];
    for (int timed = 0; timed < 2; timed++) {
        PartsRig r;
        CHECK_EQ(r.call("/midi/cc/mappings", R"([{"cc": 20, "slot": 1, "path": "/motor/speed", "max": 1000}])"), "ok");
        r.record(edit.c_str(), 4000);
        if (timed) {
            r.ready();
        } else {
            CHECK_EQ(r.call("/ensemble/timing", "\"arrival\""), "ok");
            r.go(100);  // the nodes found
        }
        CHECK_EQ(r.call("/recorder/play"), "ok");
        if (timed) r.go(Parts::kLeadMs);
        r.go(3);  // events are on multiples of 5 ms: looked at between them
        for (int i = 0; i < 799; i++) {
            std::vector<double> now = {static_cast<double>(r.node[0].speed)};
            for (PartNode& n : r.node) {
                for (auto& o : n.out) {
                    now.push_back(o.on());
                    now.push_back(o.on() ? o.frequency() : 0);
                    now.push_back(o.on() ? static_cast<double>(o.duty()) : 0);
                }
            }
            seen[timed].push_back(now);
            r.go(5);
        }
        if (timed) CHECK_EQ(r.node[0].value("/part/missed"), "0");
    }
    int differ = 0, sounding = 0;
    for (size_t i = 0; i < seen[0].size(); i++) {
        for (size_t k = 0; k < seen[0][i].size(); k++) {
            if (seen[0][i][k] > 0) sounding++;
            if (near(seen[0][i][k], seen[1][i][k], 1e-2)) continue;
            if (!differ++) printf("at %zu ms, value %zu: %f sent, %f in time\n", i * 5 + 3, k, seen[0][i][k], seen[1][i][k]);
        }
    }
    CHECK_EQ(differ, 0);
    CHECK(sounding > 3000);
}
