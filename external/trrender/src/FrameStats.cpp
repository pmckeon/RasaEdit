#include "Renderer.h"

// Per-frame drawing statistics (Renderer.h FrameStats), shared by every backend.

static thread_local FrameStats* threadStats = nullptr;
FrameStats& frameStats() {
    static FrameStats stats;
    return threadStats ? *threadStats : stats;
}
void setThreadFrameStats(FrameStats* stats) { threadStats = stats; }
void addFrameStats(const FrameStats& counts) {
    FrameStats& f = frameStats();
    f.drawCalls += counts.drawCalls;
    f.triangles += counts.triangles;
    f.textureChanges += counts.textureChanges;
    f.textureBytes += counts.textureBytes;
}

static FrameStats lastStats;
const FrameStats& lastFrameStats() { return lastStats; }
void endFrameStats() {
    lastStats = frameStats();
    const uint64_t bytes = frameStats().textureBytes;
    frameStats() = FrameStats();
    frameStats().textureBytes = bytes;   // cumulative
}
