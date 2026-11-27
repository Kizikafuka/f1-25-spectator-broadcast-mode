// SPDX-License-Identifier: MIT
// The instant replay while your car is parked in its garage (research + a test option, off by default). Watch only: no flashback.
// Before the game offers a flashback, its replay system asks every system that records the replay (a "recordable") whether a jump-in
// is allowed (ReplayStream::canJumpIn: slot 9 of each recordable; the game's loop logs "canJumpIn() for recordable '%s' returned
// false!"), and one "no" blocks it. With your car in its garage the flashback is gone, so one of them says no then.
// While a session runs the recordables are asked every 10 s (from the game's frame; every 60 s while the layout is not the one
// expected) and the ones that say no go to the log, once per
// change. With the test option on, the ones that say no while your car is parked by this addon are answered "yes", but only while the
// race is live or the replay opens (ReplaySystem +0x20: 0 live, 1 opening/closing): the pause menu can offer the instant replay. Inside
// the replay (2 playing, 4 paused) the game's own "no" stays, so its flashback button stays off: you watch, you don't jump back in.
// GameFlashbackSystem (the flashback count: flashbacks on, unlimited, used < limit) is never overridden.
// Found statically on the build of 2026-11-16: the ReplaySystem* global (patterns below) -> streams at +0x98..+0xa0 -> per stream the
// recordables at +0x18..+0x20, 0x688 bytes each: name (char*) at +8, the object at +0x10. Nothing is called unless the list holds the
// flashback count check (so the layout is the one expected).
// Included by spectator_hud.cpp after racecontrol.hpp (uses LOG, tstamp, now, mem_read, g_player, kc_garaged, sg_parked).

std::atomic<uintptr_t> fb_global{0};    // the ReplaySystem* global
std::atomic<uintptr_t> fb_gfs_body{0};  // GameFlashbackSystem's canJumpIn (the flashback count check)
std::atomic<bool> fb_force{false};      // your car is parked: the wrapped recordables answer yes

uintptr_t fb_q(uintptr_t a)
{
    uint64_t v = 0;
    return a && mem_read(a, &v, 8) ? v : 0;
}

// the first match of a pattern in the game's code (0 = none or more than one)
uintptr_t fb_scan(const char *pat)
{
    uintptr_t hit = 0;
    int n = 0;
    kizi::find_all(kizi::image_ranges(true), kizi::Pattern(pat), [&](uintptr_t a) {
        hit = a;
        return ++n < 2;
    });
    return n == 1 ? hit : 0;
}

DWORD WINAPI fb_find(void *)
{
    uintptr_t at = fb_scan("48 8B 05 ?? ?? ?? ?? 48 85 C0 74 19 C5 F8 57 C0");
    if (!at)
        at = fb_scan("48 8B 05 ?? ?? ?? ?? 83 78 20 00 0F 84");
    int32_t rel = 0;
    if (at && mem_read(at + 3, &rel, 4))
        fb_global = at + 7 + intptr_t(rel);
    fb_gfs_body = fb_scan("B0 01 80 79 20 00 74 01 C3 80 79 18 00 74 10 80 79 28 00 74 F3 8B 41 1C 3B 41 24 0F 92 D0 C3");
    LOG("flashback check: replay system %s, flashback count check %s", fb_global.load() ? "found" : "NOT found",
        fb_gfs_body.load() ? "found" : "NOT found");
    return 0;
}

// 0.2.11: the executable regions found so far are kept, so Windows is asked only about an address outside them. 0.2.10 asked
// (VirtualQuery) for every recordable's function, ~70 times every 10 s on the game's frame, and with the game's crowded memory
// each answer took ~3 ms: the game froze for 0.2 s every 10 s (2026-11-21 log: "kizi.spectator-hud on_frame 167 - 205 ms").
// Called on the game's frame only (fb_list from fb_tick).
bool fb_exec(uintptr_t a)
{
    static std::vector<std::pair<uintptr_t, uintptr_t>> known;
    if (!a || !kizi::in_image(a))
        return false;
    for (const auto &r : known)
        if (a >= r.first && a < r.second)
            return true;
    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery(reinterpret_cast<void *>(a), &m, sizeof m) || m.State != MEM_COMMIT ||
        !(m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return false;
    uintptr_t b = reinterpret_cast<uintptr_t>(m.BaseAddress);
    known.push_back({b, b + m.RegionSize});
    return true;
}

// a jmp thunk (E9 rel32) leads to its target
uintptr_t fb_target(uintptr_t fn)
{
    uint8_t b[5] = {};
    if (!mem_read(fn, b, 5) || b[0] != 0xE9)
        return fn;
    int32_t r;
    std::memcpy(&r, b + 1, 4);
    return fn + 5 + intptr_t(r);
}

using FbCan = bool (*)(void *);
// one vtable copy per recordable class (slot 9 = fb_can<K>), shared by every object of that class
struct FbClass {
    uintptr_t orig_vt = 0;    // the game's vtable
    FbCan orig = nullptr;     // its slot 9
    uint64_t *copy = nullptr; // [0] = the RTTI pointer of the game's vtable, [1..] = the vtable with slot 9 replaced
    std::string name;
};
FbClass fb_cls[6];

// the replay system's mode: 0 live, 1 opening / closing the replay, 2 playing, 4 paused (-1 = not known)
int fb_replay_mode()
{
    uintptr_t rs = fb_q(fb_global.load());
    uint32_t m = 0;
    return rs && mem_read(rs + 0x20, &m, 4) ? int(m) : -1;
}

template <int K> bool fb_can(void *self)
{
    bool r = fb_cls[K].orig(self);
    if (r || !fb_force.load())
        return r;
    int m = fb_replay_mode();
    return m == 0 || m == 1;   // live or opening: the instant replay may open; inside it the game's own "no" keeps the flashback off
}

struct FbRec {
    uintptr_t obj = 0, vt = 0, fn = 0;
    std::string name;
    bool gfs = false;
    int cls = -1;   // already wrapped: its class slot
};

// the recordables of every replay stream; false (and nothing listed) when the layout is not the one expected
bool fb_list(std::vector<FbRec> &out, std::string &why)
{
    uintptr_t rs = fb_q(fb_global.load());
    if (!rs) {
        why = "no replay system";
        return false;
    }
    uintptr_t sb = fb_q(rs + 0x98), se = fb_q(rs + 0xa0);
    if (!sb || se < sb || (se - sb) / 8 > 8) {
        why = "the replay streams are not as expected";
        return false;
    }
    bool gfs = false;
    for (uintptr_t p = sb; p < se; p += 8) {
        uintptr_t st = fb_q(p), b = st ? fb_q(st + 0x18) : 0, e = st ? fb_q(st + 0x20) : 0;
        if (!b || e < b || (e - b) % 0x688 || (e - b) / 0x688 > 256)
            continue;
        for (uintptr_t el = b; el < e; el += 0x688) {
            FbRec r;
            r.obj = fb_q(el + 0x10);
            r.vt = r.obj ? fb_q(r.obj) : 0;
            if (!r.vt)
                continue;
            for (int k = 0; k < 6; k++)
                if (fb_cls[k].copy && r.vt == reinterpret_cast<uintptr_t>(fb_cls[k].copy + 1))
                    r.cls = k;
            r.fn = r.cls >= 0 ? reinterpret_cast<uintptr_t>(fb_cls[r.cls].orig) : (kizi::in_image(r.vt) ? fb_q(r.vt + 0x48) : 0);
            if (!fb_exec(r.fn))
                continue;
            char nm[40] = {};
            if (uintptr_t np = fb_q(el + 8))
                if (!mem_read(np, nm, sizeof nm - 1))
                    mem_read(np, nm, 16);
            nm[sizeof nm - 1] = 0;
            r.name = nm[0] ? nm : "?";
            r.gfs = fb_target(r.fn) == fb_gfs_body.load();
            gfs |= r.gfs;
            out.push_back(r);
        }
    }
    if (!gfs) {
        why = "the flashback count check is not in the list (layout not confirmed), nothing asked";
        out.clear();
        return false;
    }
    return true;
}

// Point the object at its class's vtable copy (made once per class) whose slot 9 answers yes while your car is parked.
bool fb_wrap(const FbRec &r)
{
    static const FbCan hooks[6] = {fb_can<0>, fb_can<1>, fb_can<2>, fb_can<3>, fb_can<4>, fb_can<5>};
    if (r.cls >= 0)
        return true;
    int k = -1;
    for (int i = 0; i < 6 && k < 0; i++)
        if (fb_cls[i].copy && fb_cls[i].orig_vt == r.vt)
            k = i;
    if (k < 0) {
        for (int i = 0; i < 6 && k < 0; i++)
            if (!fb_cls[i].copy)
                k = i;
        if (k < 0)
            return false;
        auto copy = new uint64_t[1 + 32];   // kept for the life of the game (objects use it)
        if (!mem_read(r.vt - 8, copy, 8 * (1 + 32))) {
            delete[] copy;
            return false;
        }
        fb_cls[k].orig_vt = r.vt;
        fb_cls[k].orig = reinterpret_cast<FbCan>(r.fn);
        fb_cls[k].name = r.name;
        copy[1 + 9] = reinterpret_cast<uint64_t>(hooks[k]);
        fb_cls[k].copy = copy;
    }
    InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(r.obj), LONG64(reinterpret_cast<uintptr_t>(fb_cls[k].copy + 1)));
    return true;
}

// Every 10 s while a session runs: ask the recordables, log who says no (once per change), wrap them with the test option on.
void fb_tick(bool parked)
{
    fb_force = parked && fb_parked && g_player.load() >= 0;
    static double next = 0;
    if (!fb_global.load() || !fb_gfs_body.load() || g_player.load() < 0 || now() < next)
        return;
    next = now() + 10.0;
    std::vector<FbRec> list;
    std::string why;
    static std::string last;
    if (!fb_list(list, why)) {
        if (why != last) {
            last = why;
            LOG("%s flashback check: %s", tstamp().c_str(), why.c_str());
        }
        next = now() + 60.0;                       // 0.2.11: the layout does not change in a session: look again in a minute
        return;
    }
    std::string no;
    bool count_ok = true;
    int wrapped = 0;
    for (const auto &r : list) {
        bool can = reinterpret_cast<FbCan>(r.fn)(reinterpret_cast<void *>(r.obj));   // the game's own answer (not the wrap)
        if (r.gfs)
            count_ok = can;
        if (can)
            continue;
        no += (no.empty() ? "" : ", ") + r.name;
        if (fb_parked && parked && !r.gfs && fb_wrap(r))
            wrapped++;
    }
    std::string line = std::to_string(list.size()) + " recordables, your car " + (parked ? "parked" : "not parked") + ", say no: " +
                       (no.empty() ? "none" : no) + (count_ok ? "" : " (the flashback count says no: flashbacks off or used up)");
    if (line != last) {
        last = line;
        LOG("%s flashback check: %s%s", tstamp().c_str(), line.c_str(),
            wrapped ? (", " + std::to_string(wrapped) + " now let the instant replay open while your car is parked (test option, no flashback)").c_str() : "");
    }
}
