#pragma once
// Binary container of recorded rigid-body physics results for Team Render (docs/dev/team-render.md).
// Stores exact PhysicsWorld::BoneResult lists for frames [start, end) across N model instances.
#include "anim/Physics.h"
#include <string>
#include <string_view>
#include <vector>

namespace mmdx {

struct PhysicsTrack {
    int start = 0;
    int end = 0;
    // frames[model][frame - start] = list of simulated bone results for that model & frame.
    std::vector<std::vector<std::vector<PhysicsWorld::BoneResult>>> frames;
};

bool WritePhysicsTrack(const PhysicsTrack& track, std::string& bytes);
bool ReadPhysicsTrack(std::string_view bytes, PhysicsTrack& track, std::string& err);

}  // namespace mmdx
