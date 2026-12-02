#pragma once
// The x64 host's replica of the game process's RetainedStaticScene (S2d):
// the retained publication stream (Source/retained_publication.h) arrives as
// Op::retained fragments on the replay thread; whole messages are applied in
// order on the replica's own thread, so a large map publication never stalls
// the D3D11 replay. Call-stream mode: the replica is its own scene and draws
// nothing. Core mode (S3): it applies into the host's retained_visual_scene(),
// which the host Renderer prepares the world from; a scene command waits
// (wait_caught_up) until every publication sent before it has been applied.
// A stream failure stops the replica; core mode then loses the device.
#include "../Source/x64_remote_protocol.h"

#include <memory>
#include <string>

namespace owned { class RetainedStaticScene; }

namespace remote {

class RetainedReplica {
public:
    // target null: a scene of its own (call-stream mode); else core mode's
    // global retained scene.
    explicit RetainedReplica(owned::RetainedStaticScene* target = nullptr);
    ~RetainedReplica();
    RetainedReplica(const RetainedReplica&) = delete;
    RetainedReplica& operator=(const RetainedReplica&) = delete;
    // Replay thread: one Op::retained record's fragment.
    void fragment(const x64remote::RetainedFragment& header, const std::uint8_t* data) noexcept;
    // Replay thread, core mode: returns once every message handed over so far
    // has been applied (ring order: the scene is the one the game had when it
    // sent the next record). False with the reason once the replica stopped.
    bool wait_caught_up(std::string& failure) noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace remote
