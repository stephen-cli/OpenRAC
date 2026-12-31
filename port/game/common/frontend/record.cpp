// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// A run's pad and path in a file (docs/port/DEBUGGING.md, Going anywhere). OPENRAC_RECORD writes
// one; OPENRAC_REPLAY plays its pad back, the same buttons at the same frames, which repeats the
// run where the run is deterministic (OPENRAC_AUDIO_TICKED), and says how far the hero is from
// the recorded path; OPENRAC_WALK walks through its points
// instead, steering the left stick at the next one, so it gets there however the level's timing
// differs, and a path recorded on one build still walks on the next.
//
// The file is text, a line for each change of the pad and one for each point:
//
//   openrac-play 3 rac2-ntsc 4 retail    the game, the level and the menus' buttons recorded
//                                        (openrac/console_buttons.h: retail, cross or circle the
//                                        console's confirm button; a file of version 1 is retail)
//   f 120 bfff 128 128 128 128           from window frame 120, before control: buttons (active
//                                        low), right x y, left x y
//   c 30 ffff 128 128 128 0              the same, 30 frames after control
//   p 45 12.50 80.25 31.00               at 45 frames after control the hero was at x y z
//
//   s 40 fff7 128 128 128 128            the same, 40 window frames into a stretch without updates
//   u 210                                after 210 frames after control the game made up an update
//                                        (its frame skip, openrac_game_make_up_update)
//
// A frame after control is one update of the game (openrac_game_updates) where the game counts
// them: a late tick runs two, and the pad of a run falls on the same updates at any speed. While
// the game runs no update (the pause menu) the pad is kept by the window's frames since the last
// one, after every line before it.
//
// Which ticks make up an update (the game's own frame skip, a tick a field late) is a matter of the
// console's timing, and a run's path changes with it: the camera the hero steers by is the draw's,
// and two updates in one tick see the same one. A replay of a version 3 file makes up the updates
// its u lines name and no others, so the game runs the recording's updates however late its own
// ticks are; one of an older file makes up those its own clock asks for, and so does any replay
// with OPENRAC_REPLAY_OWN_CLOCK, whose ticks a second are then the run's own pace and not the
// recording's (its path may leave the recording's). All make up none before
// control, and the game's random numbers start from its own seed at the level's first update
// (openrac_game_run_is_scripted), not from wherever the loading left them.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "common/env.h"
#include "common/log.h"
#include "frontend.h"
#include "game/common/frontend/state.h"
#include "openrac/console_buttons.h"
#include "openrac/game_host.h"

namespace openrac::frontend {
namespace {

// A pad as the game reads it.
struct PadState {
    std::uint16_t buttons = 0xFFFF;
    std::uint8_t analog[4] = {128, 128, 128, 128};

    bool operator==(const PadState& o) const {
        return buttons == o.buttons && std::memcmp(analog, o.analog, sizeof analog) == 0;
    }
};

// A pad held from a frame on.
struct Held {
    bool from_control = false;
    bool stalled = false;  // `frame` counts the window's frames of a stretch without updates
    std::int64_t frame = 0;
    PadState pad;
};

// A point of a walk, and the frame after control it was recorded at.
struct Point {
    float x, y, z;
    std::int64_t frame = 0;
};

// The game's updates when the pad was first read after control: -1 before.
std::int64_t g_updates_at_control = -1;

// The frames after control a run is kept by: the game's updates where it counts them, the
// window's frames where it does not. -1 before control.
std::int64_t frames_of_run() {
    const std::int64_t since = since_control();
    const auto updates = static_cast<std::int64_t>(openrac_game_updates());
    if (since < 0 || updates == 0) {
        return since;
    }
    if (g_updates_at_control < 0) {
        g_updates_at_control = updates;
    }
    return updates - g_updates_at_control;
}

// The game's updates after control, from the tick's own clock and not the pad's: -1 until the pad
// has been read after control, so a made-up update counts from where the pad's lines count.
std::int64_t updates_of_run() {
    if (since_control() < 0 || g_updates_at_control < 0) {
        return -1;
    }
    return static_cast<std::int64_t>(openrac_game_updates()) - g_updates_at_control;
}

// The window's frames since the run's frame last changed: 0 while the game updates every tick,
// counting up through a pause. Asked once or more a window frame.
std::int64_t frames_stalled(std::int64_t since) {
    static std::int64_t last_since = -1;
    static std::uint64_t last_index = 0;
    static std::int64_t stalled = 0;
    if (since != last_since) {
        last_since = since;
        last_index = g->index;
        stalled = 0;
    } else if (g->index != last_index) {
        last_index = g->index;
        ++stalled;
    }
    return stalled;
}

// Every this many frames a recording notes where the hero is.
constexpr std::int64_t kPointEvery = 15;
// A walk counts a point reached this near it, in game units.
constexpr float kArrived = 2.0f;
// A hero that came no nearer the point for this many frames jumps...
constexpr int kJumpAfter = 45;
// ...and after this many the point is given up, and the walk goes on to the next.
constexpr int kGiveUpAfter = 300;
constexpr std::uint16_t kCross = 0x4000;

// The menus' buttons in a file's first line.
const char* menus_word(int confirm) {
    return confirm == OPENRAC_CONFIRM_CROSS ? "cross" : confirm == OPENRAC_CONFIRM_CIRCLE ? "circle" : "retail";
}

int menus_of(const std::string& word) {
    return word == "cross" ? OPENRAC_CONFIRM_CROSS : word == "circle" ? OPENRAC_CONFIRM_CIRCLE : OPENRAC_CONFIRM_NONE;
}

// Reads OPENRAC_REPLAY's or OPENRAC_WALK's file.
void read_play(
    const std::string& path, std::vector<Held>* pad, std::vector<Point>* points,
    std::vector<std::int64_t>* made_up = nullptr, int* file_version = nullptr
) {
    std::ifstream in(path);

    if (!in) {
        log::warn("cannot read {}", path);
        return;
    }

    std::string line;

    while (std::getline(in, line)) {
        std::istringstream row(line);
        std::string kind;
        row >> kind;

        if (kind == "openrac-play" && pad != nullptr) {
            // A replay's presses do in the menus what they did when recorded.
            int version = 0;
            std::string game, menus;
            int level = 0;
            row >> version >> game >> level >> menus;
            if (file_version != nullptr) {
                *file_version = version;
            }
            openrac_console_confirm_as_recorded(version >= 2 ? menus_of(menus) : OPENRAC_CONFIRM_NONE);
        } else if ((kind == "f" || kind == "c" || kind == "s") && pad != nullptr) {
            Held held;
            std::string buttons;
            unsigned a[4]{};
            row >> held.frame >> buttons >> a[0] >> a[1] >> a[2] >> a[3];
            held.from_control = kind == "c";
            held.stalled = kind == "s";
            held.pad.buttons =
                static_cast<std::uint16_t>(std::strtoul(buttons.c_str(), nullptr, 16));

            for (int i = 0; i < 4; ++i) {
                held.pad.analog[i] = static_cast<std::uint8_t>(a[i]);
            }

            pad->push_back(held);
        } else if (kind == "u" && made_up != nullptr) {
            std::int64_t frame = 0;
            row >> frame;
            made_up->push_back(frame);
        } else if (kind == "p" && points != nullptr) {
            std::int64_t frame = 0;
            Point p{};
            row >> frame >> p.x >> p.y >> p.z;
            p.frame = frame;
            points->push_back(p);
        }
    }

    log::info(
        "{}: {} pad changes, {} points", path, pad ? pad->size() : 0, points ? points->size() : 0
    );
}

// OPENRAC_RECORD: the pad's changes and the hero's path, as they happen.
void write_line(std::FILE* file, const std::string& line) {
    std::fwrite(line.data(), 1, line.size(), file);
}

// OPENRAC_RECORD's file, opened at the first call: null without one.
std::FILE* record_file() {
    static const std::optional<std::string> path = env_string(env::Var::Record);
    static std::FILE* file = nullptr;
    static bool first = true;

    if (path && first) {
        first = false;
        file = std::fopen(path->c_str(), "w");

        if (file == nullptr) {
            log::warn("OPENRAC_RECORD: cannot write {}", *path);
        }
    }

    return file;
}

void record(const PadState& now) {
    static PadState last;
    static std::int64_t written_frame = -1;
    static std::uint64_t written_index = ~std::uint64_t{0};
    std::FILE* file = record_file();

    if (file == nullptr) {
        return;
    }

    // Once a frame: before control the window's, after it the run's, and the window's again
    // through a stretch without updates.
    const std::int64_t since = frames_of_run();
    const std::int64_t stalled = since >= 0 ? frames_stalled(since) : 0;
    if (since >= 0 && stalled == 0 ? written_frame == since : written_index == g->index) {
        return;
    }

    written_frame = since;
    written_index = g->index;
    static bool header = false;

    if (!header && g_route.level >= 0) {
        header = true;
        write_line(
            file,
            std::format(
                "openrac-play 3 {} {} {}\n", openrac_game.id, g_route.level,
                menus_word(openrac_console_confirm_button())
            )
        );
    }

    if (!(now == last)) {
        last = now;
        write_line(
            file,
            std::format(
                "{} {} {:04x} {} {} {} {}\n",
                since < 0 ? 'f' : stalled > 0 ? 's' : 'c',
                since < 0 ? static_cast<std::int64_t>(g->index) : stalled > 0 ? stalled : since,
                static_cast<unsigned>(now.buttons),
                static_cast<unsigned>(now.analog[0]),
                static_cast<unsigned>(now.analog[1]),
                static_cast<unsigned>(now.analog[2]),
                static_cast<unsigned>(now.analog[3])
            )
        );
    }

    float p[3]{}, r[3]{};
    std::int32_t state = 0;

    if (since >= 0 && stalled == 0 && since % kPointEvery == 0 && openrac_game_hero != nullptr
        && openrac_game_hero(p, r, &state) != 0) {
        write_line(file, std::format("p {} {:.2f} {:.2f} {:.2f}\n", since, p[0], p[1], p[2]));
    }

    std::fflush(file);  // a crash keeps every frame before it
}

// OPENRAC_REPLAY's file, read at the first call.
struct Replay {
    std::vector<Held> held;
    std::vector<Point> points;
    std::vector<std::int64_t> made_up;  // the u lines' frames, in order
    int version = 0;
};

const Replay* replay_file() {
    static const std::optional<std::string> path = env_string(env::Var::Replay);
    static Replay file;
    static bool read = false;

    if (!path) {
        return nullptr;
    }

    if (!read) {
        read = true;
        read_play(*path, &file.held, &file.points, &file.made_up, &file.version);
    }

    return &file;
}

// OPENRAC_REPLAY: overrides the pad with the file's, frame by frame.
bool replay(PadState* pad) {
    static std::size_t next = 0;
    static std::size_t next_point = 0;
    static float apart_said = 1.0f;
    static PadState now;
    const Replay* file = replay_file();

    if (file == nullptr) {
        return false;
    }

    const std::vector<Held>& held = file->held;
    const std::vector<Point>& points = file->points;

    const std::int64_t since = frames_of_run();

    // How far the hero is from where the recording had him at this frame: said each time it
    // doubles, from a game unit on. A run that left its path measures another scene.
    while (next_point < points.size() && points[next_point].frame < since) {
        ++next_point;
    }
    float p[3]{}, r[3]{};
    std::int32_t state = 0;
    if (next_point < points.size() && points[next_point].frame == since
        && openrac_game_hero != nullptr && openrac_game_hero(p, r, &state) != 0) {
        const Point& was = points[next_point++];
        const float apart = std::sqrt(
            (p[0] - was.x) * (p[0] - was.x) + (p[1] - was.y) * (p[1] - was.y)
            + (p[2] - was.z) * (p[2] - was.z)
        );
        if (apart > apart_said) {
            log::warn("replay: the hero is {:.1f} from the recorded path at frame {}", apart, since);
            while (apart_said < apart) {
                apart_said *= 2.0f;
            }
        }
    }

    const std::int64_t stalled = since >= 0 ? frames_stalled(since) : 0;

    while (next < held.size()) {
        const Held& h = held[next];
        const bool due = h.stalled        ? since >= 0 && stalled >= h.frame
                         : h.from_control ? since >= h.frame
                                          : static_cast<std::int64_t>(g->index) >= h.frame;

        if (!due) {
            break;
        }

        now = h.pad;
        ++next;
    }

    *pad = now;
    return true;
}

// OPENRAC_WALK: where the walk is.
struct Walk {
    std::vector<Point> points;
    bool read = false;
    std::size_t next = 0;
    unsigned reached = 0, gave_up = 0;
    float nearest = 0.0f;
    int waited = 0;
    float forward[2] = {1.0f, 0.0f};
};

Walk g_walk;

// Steers the left stick at the next point of OPENRAC_WALK.
void walk(PadState* pad) {
    static const std::optional<std::string> path = env_string(env::Var::Walk);

    if (!path || since_control() < 0) {
        return;
    }

    if (!g_walk.read) {
        g_walk.read = true;
        read_play(*path, nullptr, &g_walk.points);
    }

    float hero[3]{}, rotation[3]{};
    std::int32_t state = 0;

    if (g_walk.next >= g_walk.points.size() || openrac_game_hero == nullptr
        || openrac_game_hero(hero, rotation, &state) == 0) {
        return;
    }

    const Point& target = g_walk.points[g_walk.next];
    const float dx = target.x - hero[0], dy = target.y - hero[1];
    const float distance = std::sqrt(dx * dx + dy * dy);

    if (distance < kArrived) {
        ++g_walk.reached;
    } else if (g_walk.waited >= kGiveUpAfter) {
        ++g_walk.gave_up;
        log::info(
            "walk: point {} ({:.1f} {:.1f} {:.1f}) given up, {:.1f} away",
            g_walk.next,
            target.x,
            target.y,
            target.z,
            distance
        );
    } else {
        if (g_walk.waited == 0 || distance < g_walk.nearest - 0.25f) {
            g_walk.nearest = distance;
            g_walk.waited = 1;
        } else {
            ++g_walk.waited;
        }

        // The left stick is relative to the camera: up its forward, right its right.
        const float ux = dx / distance, uy = dy / distance;
        const float fx = g_walk.forward[0], fy = g_walk.forward[1];
        const float ahead = ux * fx + uy * fy, across = ux * fy - uy * fx;
        pad->analog[2] =
            static_cast<std::uint8_t>(std::clamp(128.0f + across * 127.0f, 0.0f, 255.0f));
        pad->analog[3] =
            static_cast<std::uint8_t>(std::clamp(128.0f - ahead * 127.0f, 0.0f, 255.0f));

        if (g_walk.waited > kJumpAfter && g_walk.waited % kJumpAfter < 5) {
            pad->buttons = static_cast<std::uint16_t>(pad->buttons & ~kCross);
        }

        return;
    }

    ++g_walk.next;
    g_walk.waited = 0;
}

}  // namespace

// A recording, or a replay of a version 3 file: its updates are the recording's.
bool run_is_scripted() {
    const Replay* file = replay_file();
    return record_file() != nullptr || (file != nullptr && file->version >= 3);
}

bool make_up_update(bool clock_owes) {
    const Replay* file = replay_file();

    if (!run_is_scripted()) {
        return clock_owes;
    }

    // Before control (the level's arrival) none is made up, so it runs the same updates each time.
    const std::int64_t since = updates_of_run();

    if (since < 0) {
        return false;
    }

    static const bool own_clock = env::flag(env::Var::ReplayOwnClock);

    if (file == nullptr || file->version < 3 || own_clock) {
        return clock_owes;
    }

    return std::binary_search(file->made_up.begin(), file->made_up.end(), since);
}

void update_made_up() {
    std::FILE* file = record_file();
    const std::int64_t since = updates_of_run();

    if (file != nullptr && since >= 0) {
        write_line(file, std::format("u {}\n", since));
    }
}

void scripted_pad(std::uint16_t& buttons, std::uint8_t analog[4]) {
    PadState now;
    now.buttons = buttons;
    std::memcpy(now.analog, analog, sizeof now.analog);
    replay(&now);
    walk(&now);
    record(now);
    buttons = now.buttons;
    std::memcpy(analog, now.analog, sizeof now.analog);
}

void scripted_view(const float forward[3]) {
    const float length = std::sqrt(forward[0] * forward[0] + forward[1] * forward[1]);

    if (length > 0.001f) {
        g_walk.forward[0] = forward[0] / length;
        g_walk.forward[1] = forward[1] / length;
    }
}

std::string walk_state() {
    if (!g_walk.read) {
        return "null";
    }

    return std::format(
        "{{\"points\":{},\"reached\":{},\"gave_up\":{},\"next\":{}}}",
        g_walk.points.size(),
        g_walk.reached,
        g_walk.gave_up,
        g_walk.next
    );
}

}  // namespace openrac::frontend
