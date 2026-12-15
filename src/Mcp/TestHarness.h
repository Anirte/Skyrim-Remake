#pragma once
// [remake] Shared between the game, UI and render threads.
#include <atomic>
#include <mutex>
#include <chrono>
#include <string>
#include <deque>
#include <vector>
#include <format>
#include <cstdint>

namespace Harness {
    inline int64_t Now() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }
    inline std::atomic<bool> stopped{}, cancel{}, resumeRequested{}, drained{};
    inline std::atomic<int64_t> showUntil{};
    inline std::mutex guard;
    inline std::deque<std::string> events;
    inline std::string location;
    inline void Log(std::string text) {
        std::lock_guard lock(guard);
        events.push_front(std::move(text));
        if (events.size()>5) events.pop_back();
        showUntil=Now()+20000;
    }
    inline void Stop() {
        if (stopped.exchange(true)) return;
        resumeRequested=false;
        drained=false;
        cancel=true;
        Log("STOP - remote control locked");
    }
    struct Tree {
        unsigned index,slot;
        float x,y,z,wx,wy,scale,cm{};
    };
    struct Emitter {
        uintptr_t key{};
        int64_t at{};
        bool smoke{};
        unsigned count{};
        float x{},y{},z{},dx{},dy{},dz{},ageSpan{};
    };
    inline std::mutex emitterGuard;
    inline Emitter emitters[128]{};
    inline void Publish(Emitter sample) {
        std::lock_guard lock(emitterGuard);
        auto* slot=&emitters[0];
        for (auto& e:emitters) {
            if (e.key==sample.key) { slot=&e; break; }
            if (e.at<slot->at) slot=&e;
        }
        *slot=sample;
    }
    inline std::vector<Tree> trees;
    inline int64_t treeAt{};
    inline unsigned treeWorld{};
    inline uint64_t treeFrame{};

    struct GrassSample {
        int64_t at{};
        float distM{};
        float windMps{};
    };
    inline std::mutex grassGuard;
    inline GrassSample grassRing[256]{};
    inline unsigned grassCursor{};
    inline void PublishGrass(float distM, float windMps) {
        std::lock_guard lock(grassGuard);
        grassRing[grassCursor & 255u] = { Now(), distM, windMps };
        ++grassCursor;
    }
}
