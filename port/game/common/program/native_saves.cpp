// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// openrac/native_saves.h: the console's saved data for the game's saves. A save is a folder of the
// system's (one "saved data" in the XMB, with the game's icon, its level and its progress), holding
// the game's save file in the layout its card had (SAVE.BIN), so a save copied off the console is
// the card file it always was.
//
// The save utility's calls block until the player has chosen and the files are written, calling
// back on the caller's thread meanwhile, so they run on a thread of their own: the game goes on
// under the system's list, and its host waits for the outcome (openrac_native_state). A save is
// chosen first and written second: once the player has picked the saved data, its thread waits in
// the status call for the bytes the game's host then builds (openrac_native_save_bytes), so a new
// game starts only once the player has chosen. The game's later saves (a gold bolt, a planet
// reached) go to the same saved data without a dialog (openrac_native_autosave). Each save writes
// the saved data's icon too, from the picture the game's save pages showed for it (its planet).

#include "openrac/native_saves.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "assets/disc/wad.h"
#include "assets/image.h"
#include "common/env.h"
#include "common/log.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"

#ifdef OPENRAC_FRONTEND
#include "options_menu.h"
#endif

#if defined(__lv2ppu__)
#include <sys/memory.h>
#include <sysutil/msg.h>
#include <sysutil/save.h>
#ifdef OPENRAC_FRONTEND
#include <stb_image_write.h>
#endif
#endif

namespace {

using namespace openrac;

#if defined(__lv2ppu__)

// The saved data's folders: the port's title ID and the disc's serial, then a number. The title ID
// is the package's (port/build/game_pkg.sh, the console's game folder in common/env.cpp).
constexpr const char* kTitleId = "ORAC00001";
constexpr std::size_t kMaxSaves = 128;
// A save is the game's card file, some 60 KB for Ratchet & Clank.
constexpr std::uint32_t kMaxSaveBytes = 1u << 20;
constexpr const char* kSaveFile = "SAVE.BIN";
constexpr const char* kIconFile = "/dev_hdd0/game/ORAC00001/ICON0.PNG";
// How long a chosen save waits for its bytes before it gives up (a host that gave none).
constexpr auto kWriteWait = std::chrono::seconds(20);
// The save utility's own memory: none of the game's, or 3 MB of a container when it asks for one.
constexpr sys_mem_container_t kNoContainer = 0xFFFFFFFFu;
// The saved data's icon (ICON0.PNG), as the XMB shows it.
constexpr int kIconWidth = 320;
constexpr int kIconHeight = 176;
// A save's picture as the game gave it (openrac_native_picture), copied.
struct Picture {
    std::vector<std::uint8_t> lump;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

Picture copy_picture(const openrac_native_picture* picture) {
    Picture out;
    if (picture != nullptr && picture->lump != nullptr) {
        out.lump.assign(picture->lump, picture->lump + picture->size);
        out.width = picture->width;
        out.height = picture->height;
    }
    return out;
}

enum class Job { none, save, new_game, load, write };

// What the game's thread and the worker share, made once and never destroyed: the worker is
// stopped at exit (stop_worker), and nothing it waits on or works with may go before it.
struct Shared {
    std::mutex lock;
    std::condition_variable changed;
    std::string current;
    std::vector<std::uint8_t> written;
    Picture written_picture;
    std::vector<std::uint8_t> pending;
    Picture pending_picture;
    std::string pending_dir;
    std::vector<std::uint8_t> loaded;
    std::string pick;
    std::deque<std::string> picks;
    std::mutex answer_lock;
    std::condition_variable answered;
};
Shared& g_shared = *new Shared;

std::mutex& g_lock = g_shared.lock;
std::condition_variable& g_changed = g_shared.changed;
int g_state = OPENRAC_NATIVE_IDLE;
Job g_job = Job::none;
std::thread g_worker;
// The saved data the game in progress goes to ("" none).
std::string& g_current = g_shared.current;
// The bytes for the save chosen (openrac_native_save_bytes), and whether they have come.
std::vector<std::uint8_t>& g_written = g_shared.written;
Picture& g_written_picture = g_shared.written_picture;
bool g_have_written = false;
// A later save of the game's into the current saved data, the latest only, and that saved data as
// it was when the game saved (a quit after it does not take the save away).
std::vector<std::uint8_t>& g_pending = g_shared.pending;
Picture& g_pending_picture = g_shared.pending_picture;
std::string& g_pending_dir = g_shared.pending_dir;
bool g_have_pending = false;
// The program is ending: the worker finishes what it has and returns (stop_worker).
bool g_stopping = false;
// The save loaded.
std::vector<std::uint8_t>& g_loaded = g_shared.loaded;
// OPENRAC_SAVE_PICK (scripted runs): for each list in turn, the saved data's name after the prefix,
// "cancel", "full" or "list" (the last for every list after); a name is chosen without the list (the
// save utility's automatic calls), so a run needs no hands; "list" shows the system's list. The worker's: the one for the list now.
std::string& g_pick = g_shared.pick;
std::deque<std::string>& g_picks = g_shared.picks;
// The pick that backs out of the list, and the one that shows the list with no room on the drive
// (the system's own no-space message, then a new game's question).
constexpr const char* kPickCancel = "cancel";
constexpr const char* kPickFull = "full";
constexpr const char* kPickList = "list";

// A saved data chosen by name for this list (OPENRAC_SAVE_PICK), not the system's list.
bool picked_by_name() {
    return !g_pick.empty() && g_pick != kPickFull && g_pick != kPickList;
}

void next_pick() {
    if (g_picks.empty()) {
        return;
    }
    g_pick = g_picks.front();
    if (g_picks.size() > 1) {
        g_picks.pop_front();
    }
}

std::string prefix() {
    std::string serial = openrac_game.serial != nullptr ? openrac_game.serial : "GAME";
    std::string out = std::string(kTitleId) + "-";
    for (const char c : serial) {
        if (c != '_' && c != '.') {
            out += c;
        }
    }
    return out + "-";
}

std::vector<std::uint8_t> read_file(const std::string& path, std::size_t most) {
    std::vector<std::uint8_t> bytes;
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        std::uint8_t chunk[8192];
        std::size_t got;
        while ((got = std::fread(chunk, 1, sizeof chunk, f)) > 0 && bytes.size() < most) {
            bytes.insert(bytes.end(), chunk, chunk + got);
        }
        std::fclose(f);
    }
    return bytes.size() <= most ? bytes : std::vector<std::uint8_t>{};
}

// The game's icon, for the saved data's (none under RPCS3's bare program: the system's own then).
const std::vector<std::uint8_t>& icon() {
    static const std::vector<std::uint8_t>& bytes =
        *new std::vector<std::uint8_t>(read_file(kIconFile, 512 * 1024));
    return bytes;
}

std::uint32_t le32(const std::vector<std::uint8_t>& b, std::size_t at) {
    return b[at] | b[at + 1] << 8 | b[at + 2] << 16 | static_cast<std::uint32_t>(b[at + 3]) << 24;
}

// A save's icon from its picture: the part the game shows, scaled to the icon's height, its sides
// cut evenly to the icon's width, as a PNG; none when the picture is not a PIF this can read. The
// picture is a PIF (assets/world/pif.h): "2FIP", its width and height at +8 and +0xC, its format
// at +0x10 (0x13: 8-bit indices), its palette at +0x20, its indices at +0x420.
std::vector<std::uint8_t> make_icon(const Picture& picture) {
    using namespace openrac::assets;
    std::vector<std::uint8_t> png;
#ifdef OPENRAC_FRONTEND
    if (picture.lump.empty() || picture.width == 0 || picture.height == 0) {
        return png;
    }
    std::vector<std::uint8_t> pif;
    try {
        pif = disc::wad_decompress(ByteView(picture.lump.data(), picture.lump.size()));
    } catch (const std::exception& e) {
        log::warn("saved data: the save's picture did not unpack: {}", e.what());
        return png;
    }
    constexpr std::size_t kPalette = 0x20;
    constexpr std::size_t kIndices = 0x420;
    if (pif.size() < kIndices || std::memcmp(pif.data(), "2FIP", 4) != 0 || le32(pif, 0x10) != 0x13) {
        log::warn("saved data: the save's picture is no 8-bit PIF");
        return png;
    }
    const std::uint32_t width = le32(pif, 8);
    const std::uint32_t height = le32(pif, 0xC);
    if (width == 0 || height == 0 || pif.size() < kIndices + std::size_t{width} * height
        || picture.width > width || picture.height > height) {
        log::warn("saved data: the save's picture is {}x{}, smaller than its shown part", width, height);
        return png;
    }
    const RgbaImage image = decode_indexed8(
        ByteView(pif.data() + kIndices, std::size_t{width} * height), width, height,
        ByteView(pif.data() + kPalette, kIndices - kPalette)
    );
    // The shown part filling the icon's height; the icon's width of it from its middle.
    const float scale = static_cast<float>(kIconHeight) / static_cast<float>(picture.height);
    const float left = (static_cast<float>(picture.width) - kIconWidth / scale) / 2.0f;
    const auto texel = [&](int x, int y, int c) {
        x = std::clamp(x, 0, static_cast<int>(picture.width) - 1);
        y = std::clamp(y, 0, static_cast<int>(picture.height) - 1);
        return static_cast<float>(image.rgba[(static_cast<std::size_t>(y) * width + x) * 4 + c]);
    };
    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(kIconWidth) * kIconHeight * 3);
    for (int y = 0; y < kIconHeight; ++y) {
        const float sy = (static_cast<float>(y) + 0.5f) / scale - 0.5f;
        const int y0 = static_cast<int>(std::floor(sy));
        const float fy = sy - static_cast<float>(y0);
        for (int x = 0; x < kIconWidth; ++x) {
            const float sx = left + (static_cast<float>(x) + 0.5f) / scale - 0.5f;
            const int x0 = static_cast<int>(std::floor(sx));
            const float fx = sx - static_cast<float>(x0);
            for (int c = 0; c < 3; ++c) {
                const float top = texel(x0, y0, c) * (1 - fx) + texel(x0 + 1, y0, c) * fx;
                const float bottom = texel(x0, y0 + 1, c) * (1 - fx) + texel(x0 + 1, y0 + 1, c) * fx;
                rgb[(static_cast<std::size_t>(y) * kIconWidth + x) * 3 + c] =
                    static_cast<std::uint8_t>(top * (1 - fy) + bottom * fy + 0.5f);
            }
        }
    }
    stbi_write_png_to_func(
        [](void* context, void* data, int size) {
            auto* out = static_cast<std::vector<std::uint8_t>*>(context);
            const auto* bytes = static_cast<const std::uint8_t*>(data);
            out->insert(out->end(), bytes, bytes + size);
        },
        &png, kIconWidth, kIconHeight, 3, rgb.data(), kIconWidth * 3
    );
#else
    (void)picture;
#endif
    return png;
}

// The XMB's lines for a save: the game, the level, and the progress (English).
void describe(const std::vector<std::uint8_t>& save, sysSaveSystemFileParam& param) {
    std::memset(&param, 0, sizeof param);
    std::snprintf(param.title, sizeof param.title, "%s", "Ratchet & Clank");
    std::snprintf(param.listParameter, sizeof param.listParameter, "%s", "SAVE");
    const openrac_game_play* play = openrac_game_play_host;
    std::int32_t level = -1, bolts = 0, gold_bolts = 0, seconds = 0;
    if (play == nullptr || play->save_info == nullptr
        || !play->save_info(
            save.data(), static_cast<std::uint32_t>(save.size()), &level, &bolts, &gold_bolts,
            &seconds
        )) {
        return;
    }
    if (play->level_names != nullptr && level >= 0 && level < play->levels) {
        std::snprintf(param.subtitle, sizeof param.subtitle, "%s", play->level_names[level]);
    }
    std::snprintf(
        param.detail,
        sizeof param.detail,
        "Bolts: %d\nGold bolts: %d\nTime played: %d:%02d:%02d",
        bolts,
        gold_bolts,
        seconds / 3600,
        seconds / 60 % 60,
        seconds % 60
    );
}

// ---- What the save utility calls back with (on the worker's thread) ----

// One call's work: what is written or read, and how far the file calls have come.
struct Call {
    bool save = false;
    std::vector<std::uint8_t> bytes;  // a save's, given before the files are written
    Picture picture;                  // the save's picture, given with its bytes
    std::vector<std::uint8_t> icon;   // the icon made of it (none: the icon as it is)
    sysSaveSystemFileParam param{};
    std::string dir;
    std::string new_dir;  // a save's name for new saved data
    int file_step = 0;
    bool have_icon = false;
    std::vector<std::uint8_t> read;  // a load's
    std::uint32_t read_size = 0;
    bool waited = false;  // a save chose, and the game's bytes came (or did not)
    bool no_room = false; // the drive had not the room the save needs
};

// The next free name for new saved data: one past the highest number listed.
std::string next_name(const sysSaveListIn* in) {
    const std::string p = prefix();
    int highest = 0;
    for (std::uint32_t i = 0; i < in->numDirectories; ++i) {
        const char* name = in->directoryList[i].directoryName;
        if (std::strncmp(name, p.c_str(), p.size()) == 0) {
            highest = std::max(highest, std::atoi(name + p.size()));
        }
    }
    char out[SYS_SAVE_MAX_DIRECTORY_NAME];
    std::snprintf(out, sizeof out, "%s%04d", p.c_str(), highest + 1);
    return out;
}

void on_list(sysSaveCallbackResult* result, sysSaveListIn* in, sysSaveListOut* out) {
    Call& call = *static_cast<Call*>(result->user_data);
    static sysSaveNewSaveGame fresh;
    static sysSaveNewSaveGameIcon fresh_icon;
    static char focus[SYS_SAVE_MAX_DIRECTORY_NAME];
    {
        std::lock_guard lock(g_lock);
        std::snprintf(focus, sizeof focus, "%s", g_current.c_str());
    }
    out->focus = focus[0] != '\0' ? SYS_SAVE_FOCUS_POSITION_DIRECTORY_NAME
                                  : (call.save ? SYS_SAVE_FOCUS_POSITION_NEW_SAVE
                                               : SYS_SAVE_FOCUS_POSITION_LATEST);
    out->focusDirectoryName = focus;
    log::verbose("saved data: the list, {} saved data in it", in->numDirectories);
    out->numDirectories = in->numDirectories;
    out->directoryList = in->directoryList;
    out->newSaveGame = nullptr;
    if (call.save) {
        call.new_dir = next_name(in);
        std::memset(&fresh, 0, sizeof fresh);
        std::memset(&fresh_icon, 0, sizeof fresh_icon);
        fresh.position = SYS_SAVE_NEW_SAVE_POSITION_TOP;
        fresh.directoryName = call.new_dir.data();
        if (!icon().empty()) {
            fresh_icon.iconBufferSize = static_cast<u32>(icon().size());
            fresh_icon.iconBuffer = const_cast<std::uint8_t*>(icon().data());
            fresh.icon = &fresh_icon;
        }
        out->newSaveGame = &fresh;
    }
    result->result = SYS_SAVE_CALLBACK_RESULT_CONTINUE;
}

// A save's bytes: given (an autosave's), or, for a save chosen on the list, waited for here: the
// game's host builds them once the choice is known.
bool bytes_for_save(Call& call) {
    if (call.waited || !call.bytes.empty()) {
        return !call.bytes.empty();
    }
    call.waited = true;
    std::unique_lock lock(g_lock);
    g_state = OPENRAC_NATIVE_CHOSEN;
    g_have_written = false;
    g_changed.notify_all();
    log::verbose("saved data: waiting for the save's bytes");
    if (!g_changed.wait_for(lock, kWriteWait, [] { return g_have_written; })) {
        log::warn("saved data: the game gave no save; nothing saved");
        return false;
    }
    call.bytes = std::move(g_written);
    call.picture = std::move(g_written_picture);
    log::verbose("saved data: the save's bytes, {} of them", call.bytes.size());
    if (call.bytes.empty()) {
        return false;
    }
    g_written.clear();
    g_written_picture = Picture{};
    g_have_written = false;
    return true;
}

bool has_file(const sysSaveStatusIn* in, const char* name, std::uint64_t* size) {
    for (std::uint32_t i = 0; i < in->numFiles; ++i) {
        if (std::strcmp(in->fileList[i].filename, name) == 0) {
            if (size != nullptr) {
                *size = in->fileList[i].fileSize;
            }
            return true;
        }
    }
    return false;
}

void on_status(sysSaveCallbackResult* result, sysSaveStatusIn* in, sysSaveStatusOut* out) {
    Call& call = *static_cast<Call*>(result->user_data);
    call.dir = in->directoryStatus.directoryName;
    log::verbose("saved data: {} chosen ({})", call.dir, in->isNew ? "new" : "there");
    out->setParam = nullptr;
    out->recreateMode = SYS_SAVE_RECREATE_MODE_OVERWRITE_NOT_CORRUPTED;
    if (!call.save) {
        std::uint64_t size = 0;
        if (in->isNew || !has_file(in, kSaveFile, &size) || size == 0 || size > kMaxSaveBytes) {
            result->result = SYS_SAVE_CALLBACK_RESULT_CORRUPTED;
            return;
        }
        call.read_size = static_cast<std::uint32_t>(size);
        result->result = SYS_SAVE_CALLBACK_RESULT_CONTINUE;
        return;
    }
    if (!bytes_for_save(call)) {
        result->result = SYS_SAVE_CALLBACK_RESULT_ERROR;
        return;
    }
    // The icon: the save's own picture, else the game's icon for saved data that has none.
    call.have_icon = has_file(in, "ICON0.PNG", nullptr);
    call.icon = make_icon(call.picture);
    const std::size_t icon_size =
        !call.icon.empty() ? call.icon.size() : (call.have_icon ? 0 : icon().size());
    // The room it takes: the file, the icon, and the system's own files.
    const std::int64_t need_kb = static_cast<std::int64_t>((call.bytes.size() + icon_size) / 1024)
                                 + 1 + (in->isNew ? 100 : 0);
    const std::int64_t room_kb =
        g_pick == kPickFull ? 0 : static_cast<std::int64_t>(in->freeSpaceKB) + in->sizeKB;
    if (need_kb > room_kb) {
        result->result = SYS_SAVE_CALLBACK_RESULT_NO_SPACE_LEFT;
        result->missingSpaceKB = static_cast<s32>(need_kb - room_kb);
        call.no_room = true;
        return;
    }
    describe(call.bytes, call.param);
    out->setParam = &call.param;
    result->result = SYS_SAVE_CALLBACK_RESULT_CONTINUE;
}

void on_file(sysSaveCallbackResult* result, sysSaveFileIn*, sysSaveFileOut* out) {
    Call& call = *static_cast<Call*>(result->user_data);
    static char save_name[SYS_SAVE_MAX_FILE_NAME];
    std::snprintf(save_name, sizeof save_name, "%s", kSaveFile);
    std::memset(out, 0, sizeof *out);
    const int step = call.file_step++;
    if (!call.save) {
        if (step == 0) {
            call.read.assign(call.read_size, 0);
            out->fileOperation = SYS_SAVE_FILE_OPERATION_READ;
            out->fileType = SYS_SAVE_FILETYPE_STANDARD_FILE;
            out->filename = save_name;
            out->size = call.read_size;
            out->bufferSize = call.read_size;
            out->buffer = call.read.data();
            result->result = SYS_SAVE_CALLBACK_RESULT_CONTINUE;
            return;
        }
        result->result = SYS_SAVE_CALLBACK_RESULT_DONE;
        return;
    }
    if (step == 0) {
        out->fileOperation = SYS_SAVE_FILE_OPERATION_WRITE;
        out->fileType = SYS_SAVE_FILETYPE_STANDARD_FILE;
        out->filename = save_name;
        out->size = static_cast<u32>(call.bytes.size());
        out->bufferSize = static_cast<u32>(call.bytes.size());
        out->buffer = call.bytes.data();
        result->result = SYS_SAVE_CALLBACK_RESULT_CONTINUE;
        return;
    }
    // The save's icon, else the game's for saved data that has no icon yet.
    const std::vector<std::uint8_t>& written_icon =
        !call.icon.empty() || call.have_icon ? call.icon : icon();
    if (step == 1 && !written_icon.empty()) {
        out->fileOperation = SYS_SAVE_FILE_OPERATION_WRITE;
        out->fileType = SYS_SAVE_FILETYPE_CONTENT_ICON0;
        out->size = static_cast<u32>(written_icon.size());
        out->bufferSize = static_cast<u32>(written_icon.size());
        out->buffer = const_cast<std::uint8_t*>(written_icon.data());
        result->result = SYS_SAVE_CALLBACK_RESULT_CONTINUE;
        return;
    }
    result->result = SYS_SAVE_CALLBACK_RESULT_DONE;
}

// ---- The worker ----

struct Buffers {
    std::vector<std::uint8_t> room =
        std::vector<std::uint8_t>(kMaxSaves * sizeof(sysSaveDirectoryList) + 4096);
    sysSaveBufferSettings settings{};
    Buffers() {
        settings.maxDirectories = kMaxSaves;
        settings.maxFiles = 8;
        settings.bufferSize = static_cast<u32>(room.size());
        settings.buffer = room.data();
    }
};

// A call of the save utility, again with a container of its own if it wants memory of its own.
template <typename F>
s32 with_memory(const char* what, F call) {
    s32 r = call(kNoContainer);
    if (r == static_cast<s32>(SYS_SAVE_RETURN_ERROR_INVALID_ARG)
        || r == static_cast<s32>(SYS_SAVE_RETURN_ERROR_INTERNAL)) {
        sys_mem_container_t container = 0;
        if (sysMemContainerCreate(&container, 3u << 20) == 0) {
            log::info("saved data: {} wanted memory of its own ({:#x}): 3 MB", what, static_cast<u32>(r));
            r = call(container);
            sysMemContainerDestroy(container);
        }
    }
    return r;
}

s32 run_save(Call& call) {
    Buffers b;
    char prefix_text[SYS_SAVE_MAX_DIRECTORY_NAME];
    std::snprintf(prefix_text, sizeof prefix_text, "%s", prefix().c_str());
    if (picked_by_name()) {
        static char dir[SYS_SAVE_MAX_DIRECTORY_NAME];
        std::snprintf(dir, sizeof dir, "%s%s", prefix_text, g_pick.c_str());
        return with_memory("an automatic save", [&](sys_mem_container_t c) {
            call.file_step = 0;
            return sysSaveAutoSave2(
                SYS_SAVE_CURRENT_VERSION, dir, SYS_SAVE_ERROR_DIALOG_NONE, &b.settings, on_status,
                on_file, c, &call
            );
        });
    }
    sysSaveListSettings list{};
    list.sortType = SYS_SAVE_SORT_TYPE_TIMESTAMP;
    list.sortOrder = SYS_SAVE_SORT_ORDER_DESCENDING;
    list.pathPrefix = prefix_text;
    return with_memory("the list to save", [&](sys_mem_container_t c) {
        call.file_step = 0;
        return sysSaveListSave2(
            SYS_SAVE_CURRENT_VERSION, &list, &b.settings, on_list, on_status, on_file, c, &call
        );
    });
}

s32 run_load(Call& call) {
    Buffers b;
    char prefix_text[SYS_SAVE_MAX_DIRECTORY_NAME];
    std::snprintf(prefix_text, sizeof prefix_text, "%s", prefix().c_str());
    if (picked_by_name()) {
        static char dir[SYS_SAVE_MAX_DIRECTORY_NAME];
        std::snprintf(dir, sizeof dir, "%s%s", prefix_text, g_pick.c_str());
        return with_memory("an automatic load", [&](sys_mem_container_t c) {
            call.file_step = 0;
            return sysSaveAutoLoad2(
                SYS_SAVE_CURRENT_VERSION, dir, SYS_SAVE_ERROR_DIALOG_NONE, &b.settings, on_status,
                on_file, c, &call
            );
        });
    }
    sysSaveListSettings list{};
    list.sortType = SYS_SAVE_SORT_TYPE_TIMESTAMP;
    list.sortOrder = SYS_SAVE_SORT_ORDER_DESCENDING;
    list.pathPrefix = prefix_text;
    return with_memory("the list to load", [&](sys_mem_container_t c) {
        call.file_step = 0;
        return sysSaveListLoad2(
            SYS_SAVE_CURRENT_VERSION, &list, &b.settings, on_list, on_status, on_file, c, &call
        );
    });
}

s32 run_write(Call& call, const std::string& dir) {
    Buffers b;
    return with_memory("a save into the same saved data", [&](sys_mem_container_t c) {
        call.file_step = 0;
        return sysSaveAutoSave2(
            SYS_SAVE_CURRENT_VERSION, dir.c_str(), SYS_SAVE_ERROR_DIALOG_SHOW, &b.settings,
            on_status, on_file, c, &call
        );
    });
}

// A new game that cannot be saved (the system has said how much room is missing): the player
// chooses between playing on without saving and going back. The answer comes through the
// system's callbacks, which the window's frames run (platform/lv2_events.cpp).
std::mutex& g_answer_lock = g_shared.answer_lock;
std::condition_variable& g_answered = g_shared.answered;
int g_answer = -1;

void on_answer(msgButton button, void*) {
    std::lock_guard lock(g_answer_lock);
    g_answer = button == MSG_DIALOG_BTN_YES ? 1 : 0;
    g_answered.notify_all();
}

bool play_unsaved() {
    {
        std::lock_guard lock(g_answer_lock);
        g_answer = -1;
    }
    const msgType type = static_cast<msgType>(
        MSG_DIALOG_NORMAL | MSG_DIALOG_BTN_TYPE_YESNO | MSG_DIALOG_DEFAULT_CURSOR_NO
    );
    // In the game's language (options_menu::language's order), which starts as the console's, the
    // language of the system's own message before it.
    static constexpr const char* kQuestions[] = {
        "There is not enough free space to save this game.\nPlay without saving?",
        "Il n'y a pas assez d'espace libre pour sauvegarder cette partie.\nJouer sans sauvegarder ?",
        "Es ist nicht genug freier Speicherplatz vorhanden, um dieses Spiel zu speichern.\n"
        "Ohne Speichern spielen?",
        "No hay suficiente espacio libre para guardar esta partida.\n¿Jugar sin guardar?",
        "Lo spazio libero non è sufficiente per salvare questa partita.\nGiocare senza salvare?",
    };
#ifdef OPENRAC_FRONTEND
    const char* question = kQuestions[openrac::frontend::options_menu::language()];
#else
    const char* question = kQuestions[0];
#endif
    if (msgDialogOpen2(type, question, on_answer, nullptr, nullptr) != 0) {
        return false;
    }
    std::unique_lock lock(g_answer_lock);
    g_answered.wait(lock, [] { return g_answer >= 0; });
    return g_answer == 1;
}

int outcome(s32 r) {
    if (r == SYS_SAVE_RETURN_DONE) {
        return OPENRAC_NATIVE_DONE;
    }
    return r == SYS_SAVE_RETURN_CANCELED ? OPENRAC_NATIVE_CANCELED : OPENRAC_NATIVE_FAILED;
}

void work() {
    for (;;) {
        Job job;
        std::vector<std::uint8_t> pending;
        Picture pending_picture;
        std::string dir;
        {
            std::unique_lock lock(g_lock);
            g_changed.wait(lock, [] { return g_job != Job::none || g_have_pending || g_stopping; });
            if (g_job == Job::none && !g_have_pending) {
                return;  // stopping, with nothing left to write
            }
            job = g_job;
            if (job == Job::none) {
                job = Job::write;
                pending = std::move(g_pending);
                g_pending.clear();
                pending_picture = std::move(g_pending_picture);
                g_pending_picture = Picture{};
                g_have_pending = false;
                dir = std::move(g_pending_dir);
                g_pending_dir.clear();
            }
            g_job = Job::none;
        }
        Call call;
        log::verbose("saved data: {}", job == Job::load ? "a load" : job == Job::write ? "a write" : "a save");
        if (job == Job::save || job == Job::new_game) {
            call.save = true;
            next_pick();
            const s32 r = g_pick == kPickCancel ? SYS_SAVE_RETURN_CANCELED : run_save(call);
            log::info("saved data: a save into {}: {:#x}", call.dir, static_cast<u32>(r));
            const bool unsaved =
                job == Job::new_game && r != SYS_SAVE_RETURN_DONE && call.no_room && play_unsaved();
            std::lock_guard lock(g_lock);
            g_state = unsaved ? OPENRAC_NATIVE_UNSAVED : outcome(r);
            if (g_state == OPENRAC_NATIVE_DONE) {
                g_current = call.dir;
            }
            g_changed.notify_all();
        } else if (job == Job::load) {
            next_pick();
            const s32 r = g_pick == kPickCancel ? SYS_SAVE_RETURN_CANCELED : run_load(call);
            log::info(
                "saved data: a load from {}: {:#x}, {} bytes", call.dir, static_cast<u32>(r),
                call.read.size()
            );
            std::lock_guard lock(g_lock);
            g_state = outcome(r);
            if (g_state == OPENRAC_NATIVE_DONE) {
                g_loaded = std::move(call.read);
                g_current = call.dir;
            }
            g_changed.notify_all();
        } else if (!dir.empty()) {
            call.save = true;
            call.bytes = std::move(pending);
            call.picture = std::move(pending_picture);
            const s32 r = run_write(call, dir);
            if (r != SYS_SAVE_RETURN_DONE) {
                log::warn("saved data: the save into {} failed: {:#x}", dir, static_cast<u32>(r));
            }
        }
    }
}

// At the program's end: the worker is woken, writes what it still has, and is waited for (a
// worker left waiting kept the program from ending). A worker in the system's list is not waited
// for: the list waits for the player, and the program ended under it would never end.
void stop_worker() {
    bool in_list = false;
    {
        std::lock_guard lock(g_lock);
        g_stopping = true;
        in_list = g_state == OPENRAC_NATIVE_BUSY || g_state == OPENRAC_NATIVE_CHOSEN;
    }
    g_changed.notify_all();
    try {
        if (in_list) {
            log::warn("saved data: the program ends with the system's list up; nothing saved");
            g_worker.detach();
        } else if (g_worker.joinable()) {
            g_worker.join();
        }
    } catch (const std::system_error&) {
        // Already gone (a join of an ended thread throws on the console): nothing to wait for.
    }
}

bool start() {
    static const bool started = [] {
        // --no-card, custom maps and destinations play without saves; the
        // game's own card code then reports the missing card as before.
        if (openrac_game_no_card) {
            return false;
        }
        if (const auto pick = env::value(env::Var::SavePick)) {
            const std::string text(*pick);
            for (std::size_t from = 0; from <= text.size();) {
                const std::size_t comma = std::min(text.find(',', from), text.size());
                if (comma > from) {
                    g_picks.push_back(text.substr(from, comma - from));
                }
                from = comma + 1;
            }
        }
        g_worker = std::thread(work);
        std::atexit(stop_worker);
        log::info("saved data: the console's, {}*", prefix());
        return true;
    }();
    return started;
}

void ask(Job job) {
    if (!start()) {
        return;
    }
    std::lock_guard lock(g_lock);
    if (g_state == OPENRAC_NATIVE_BUSY || g_state == OPENRAC_NATIVE_CHOSEN || g_job != Job::none) {
        return;
    }
    g_state = OPENRAC_NATIVE_BUSY;
    g_job = job;
    g_changed.notify_all();
}

#endif  // __lv2ppu__

}  // namespace

extern "C" {

#if defined(__lv2ppu__)

int openrac_native_saves_on(void) {
    return start() ? 1 : 0;
}

void openrac_native_save_choose(int new_game) {
    ask(new_game ? Job::new_game : Job::save);
}

void openrac_native_load_choose(void) {
    ask(Job::load);
}

int openrac_native_state(void) {
    std::lock_guard lock(g_lock);
    return g_state;
}

void openrac_native_save_bytes(
    const uint8_t* bytes, uint32_t size, const openrac_native_picture* picture
) {
    std::lock_guard lock(g_lock);
    if (g_state != OPENRAC_NATIVE_CHOSEN || g_have_written) {
        return;
    }
    g_written.assign(bytes, bytes + (bytes != nullptr ? size : 0));
    g_written_picture = copy_picture(picture);
    g_have_written = true;
    g_changed.notify_all();
}

void openrac_native_autosave(
    const uint8_t* bytes, uint32_t size, const openrac_native_picture* picture
) {
    if (bytes == nullptr || size == 0 || size > kMaxSaveBytes) {
        return;
    }
    std::lock_guard lock(g_lock);
    if (g_current.empty()) {
        return;
    }
    g_pending.assign(bytes, bytes + size);
    g_pending_picture = copy_picture(picture);
    g_pending_dir = g_current;
    g_have_pending = true;
    g_changed.notify_all();
}

int openrac_native_in_use(void) {
    std::lock_guard lock(g_lock);
    return g_current.empty() ? 0 : 1;
}

const uint8_t* openrac_native_loaded(uint32_t* size) {
    std::lock_guard lock(g_lock);
    if (size != nullptr) {
        *size = static_cast<uint32_t>(g_loaded.size());
    }
    return g_loaded.empty() ? nullptr : g_loaded.data();
}

void openrac_native_end(void) {
    std::lock_guard lock(g_lock);
    if (g_state != OPENRAC_NATIVE_BUSY && g_state != OPENRAC_NATIVE_CHOSEN) {
        g_state = OPENRAC_NATIVE_IDLE;
        g_loaded.clear();
    }
}

void openrac_native_forget(void) {
    std::lock_guard lock(g_lock);
    g_current.clear();
}

uint32_t openrac_native_save_notice(uint32_t game) {
    // The game's own sentence after the icon, less its Memory Card (PS2), in each of the game's
    // languages (options_menu::language's order: English, French, German, Spanish, Italian).
    static constexpr const char* kSentences[] = {
        "While this icon is on screen, do not turn off the power.",
        "Tant qu'il reste affiché à l'écran, tu ne dois pas éteindre la console.",
        "Schalte die Konsole nicht aus, solange dieses Symbol erscheint.",
        "Mientras este icono esté en la pantalla, no apagues la consola.",
        "Quando l'icona appare sullo schermo non spegnere la console.",
    };
    // The notice's room: the game copies it into 0x400 bytes before it draws it.
    constexpr gaddr kRoom = 0x400;
    static gaddr room = 0;
    if (game == 0 || !start()) {
        return 0;
    }
    // The game's text up to its icon (the bytes below 2 its draw stops at) and the icon's bytes.
    std::string text;
    gaddr at = game;
    for (; text.size() < kRoom && GREF(std::uint8_t, at) >= 2; ++at) {
        text += static_cast<char>(GREF(std::uint8_t, at));
    }
    if (GREF(std::uint8_t, at) == 0) {
        return 0;  // no icon: a text this cannot place a sentence in
    }
    for (; text.size() < kRoom && GREF(std::uint8_t, at) == 1; ++at) {
        text += '\1';
    }
#ifdef OPENRAC_FRONTEND
    namespace options_menu = openrac::frontend::options_menu;
    text += options_menu::game_text(kSentences[options_menu::language()]);
#else
    text += kSentences[0];
#endif
    if (room == 0) {
        room = openrac_guest_static(kRoom);
    }
    const std::size_t length = std::min<std::size_t>(text.size(), kRoom - 1);
    openrac_guest_import(room, text.data(), length);
    GREF(char, room + static_cast<gaddr>(length)) = 0;
    return room;
}

#else

int openrac_native_saves_on(void) {
    return 0;
}
void openrac_native_save_choose(int) {}
void openrac_native_load_choose(void) {}
int openrac_native_state(void) {
    return OPENRAC_NATIVE_IDLE;
}
void openrac_native_save_bytes(const uint8_t*, uint32_t, const openrac_native_picture*) {}
void openrac_native_autosave(const uint8_t*, uint32_t, const openrac_native_picture*) {}
int openrac_native_in_use(void) {
    return 0;
}
const uint8_t* openrac_native_loaded(uint32_t* size) {
    if (size != nullptr) {
        *size = 0;
    }
    return nullptr;
}
void openrac_native_end(void) {}
void openrac_native_forget(void) {}
uint32_t openrac_native_save_notice(uint32_t) {
    return 0;
}

#endif

}  // extern "C"
