#pragma once
// Runtime pose of a PMX model: bone hierarchy evaluation (append/IK), morphs, rigid-body
// physics, and the per-frame data the GPU needs (skinning matrices + vertex morph deltas).
// Matrices follow DirectXMath row-vector convention: v' = v * M.
#include "anim/Physics.h"
#include "asset/PmxModel.h"
#include <DirectXMath.h>
#include <memory>
#include <string_view>
#include <vector>

namespace mmdx {

using DirectX::XMFLOAT4X4;

class ModelInstance {
public:
    explicit ModelInstance(std::shared_ptr<const PmxModel> model);
    ~ModelInstance();

    const PmxModel& Model() const { return *model_; }
    const std::shared_ptr<const PmxModel>& ModelPtr() const { return model_; }

    // Clears animation translations/rotations, morph weights, and re-enables all IK.
    void ResetPose();

    // Animation input (bone-local, relative to rest pose), as produced by VMD evaluation.
    void SetBoneAnim(int bone, const XMFLOAT3& translation, const XMFLOAT4& rotation);
    void SetMorphWeight(int morph, float weight);
    void SetIkEnabled(int ikBone, bool enabled);
    // Current animation input (what SetBoneAnim / SetMorphWeight last wrote; identity / 0 after ResetPose).
    const XMFLOAT3& BoneAnimTranslation(int bone) const { return bones_[bone].animT; }
    const XMFLOAT4& BoneAnimRotation(int bone) const { return bones_[bone].animR; }
    float MorphWeight(int morph) const { return morphWeight_[morph]; }
    // Placement of the whole model in the world (parent of the root bones; identity by default).
    // Not touched by ResetPose. Physics follows it (call ResetPhysics after changing it).
    void SetRootTransform(const XMFLOAT4X4& m);
    const XMFLOAT4X4& RootTransform() const { return root_; }
    // Uniform display scale about the model origin (feet), applied to the skinning matrices and
    // BoneWorldPosition only. Physics keeps simulating at the original size, so hair and skirts
    // behave the same at any scale. Takes effect at the next UpdatePose.
    void SetScale(float s) { scale_ = s > 0.0f ? s : 1.0f; }
    float Scale() const { return scale_; }

    // Rigid-body physics. Off by default (stages, thumbnails); the world is built on first enable.
    // Models without simulated bodies stay a no-op.
    void EnablePhysics(bool enabled);
    // Applies a global wind to the internal physics world (harmless when physics is off / no dynamic bodies).
    void SetWind(const DirectX::XMFLOAT3& dir, float strength, float gust, float gustFreq, float jitter);
    // The internal physics world's gravity (PhysicsWorld::SetGravity; a no-op until physics is enabled).
    void SetGravity(float acceleration, const DirectX::XMFLOAT3& direction);
    bool PhysicsEnabled() const { return physicsEnabled_; }
    // Bullet substep cap per UpdatePose. A slow frame then drops simulated time instead of asking
    // for more substeps (spiral of death). Interactive play uses a low cap, offline renders 10.
    void SetPhysicsMaxSubsteps(int n) { physicsMaxSubsteps_ = n > 0 ? n : 1; }
    // The next UpdatePose teleports the bodies to the animated pose and lets them settle
    // instead of simulating the jump. Call after seeks, loops, and on the first frame. `windClock` is the wind's gust
    // clock from there on (PhysicsWorld::Reset; the studio passes the timeline time).
    void ResetPhysics(float windClock = 0.0f) {
        physicsResetPending_ = true;
        physicsResetClock_ = windClock;
    }
    // The rigid-body results applied by the last UpdatePose (empty when no physics ran).
    const std::vector<PhysicsWorld::BoneResult>& LastPhysicsResults() const { return physicsOut_; }
    // While non-null, UpdatePose never steps or resets Bullet and applies *frame through the exact
    // same write-back as RunPhysics. Null restores normal simulation. An empty frame applies nothing.
    void SetPhysicsPlayback(const std::vector<PhysicsWorld::BoneResult>* frame) { physicsPlayback_ = frame; }

    // Evaluates morphs -> bones (hierarchy, append, IK) -> physics advanced by physicsDt seconds
    // (if enabled) -> after-physics bones -> skinning matrices.
    void UpdatePose(float physicsDt = 0.0f);

    // Per bone: inverse(bind) * world, i.e. translate(-restPosition) * boneWorld.
    const std::vector<XMFLOAT4X4>& SkinMatrices() const { return skin_; }
    // Per vertex position offsets from vertex morphs (size == vertex count).
    const std::vector<XMFLOAT3>& VertexMorphDeltas() const { return morphDelta_; }
    // Incremented every time VertexMorphDeltas() content changes.
    uint64_t MorphVersion() const { return morphVersion_; }
    // Material morphs (PMX semantics): per material, final = base * mul + add, where multiply
    // offsets accumulate as mul *= lerp(1, offset, weight) and add offsets as add += offset * weight
    // (material index -1 = every material). Texture/sphere/toon factors stay separate (the shaders
    // apply them to the sampled colour). Both vectors are empty while the model has no material
    // morph; else they have one entry per material. `operation` is unused here.
    const std::vector<PmxMorph::MaterialOffset>& MaterialMul() const { return materialMul_; }
    const std::vector<PmxMorph::MaterialOffset>& MaterialAdd() const { return materialAdd_; }
    // Incremented every time MaterialMul()/MaterialAdd() change (0: identity factors).
    uint64_t MaterialVersion() const { return materialVersion_; }

    XMFLOAT3 BoneWorldPosition(int bone) const;
    const XMFLOAT4X4& BoneWorld(int bone) const { return bones_[bone].world; }

private:
    struct BoneState {
        XMFLOAT3 animT{}; XMFLOAT4 animR{0, 0, 0, 1};    // from motion
        XMFLOAT3 morphT{}; XMFLOAT4 morphR{0, 0, 0, 1};  // from bone morphs
        XMFLOAT4 ikR{0, 0, 0, 1};                        // from IK solve
        XMFLOAT3 appendT{}; XMFLOAT4 appendR{0, 0, 0, 1};// resolved append (付与) result
        XMFLOAT4X4 local{}, world{};
        bool ikEnabled = true;
    };

    void ApplyMorphs();
    void AddMorph(int morph, float weight, int depth);
    void UpdateLocal(int bone);
    void UpdateWorld(int bone);
    void UpdateWorldRecursive(int bone);
    void SolveIk(int ikBone);
    void EvaluateAppendAndIk(int bone);
    void RunPhysics(float dt);
    void ApplyPhysicsResults(const std::vector<PhysicsWorld::BoneResult>& results);
    XMFLOAT4 AnimRotation(int bone) const;     // morphR * animR (before append/IK)
    XMFLOAT3 AnimTranslation(int bone) const;

    std::shared_ptr<const PmxModel> model_;
    std::vector<BoneState> bones_;
    std::vector<int> order_;                // evaluation order: before-physics bones by layer, then after-physics
    size_t afterPhysicsBegin_ = 0;          // first index in order_ of an after-physics bone
    std::vector<std::vector<int>> children_;
    std::vector<float> morphWeight_;
    std::vector<float> appliedMorphWeight_; // last weights used to build morphDelta_
    std::vector<float> pendingVertexWeight_;// scratch: effective vertex-morph weights this frame
    std::vector<float> pendingMaterialWeight_;  // effective material-morph weights this frame (empty: none in model)
    std::vector<float> appliedMaterialWeight_;  // weights materialMul_/materialAdd_ were built from
    std::vector<PmxMorph::MaterialOffset> materialMul_, materialAdd_;
    uint64_t materialVersion_ = 0;
    void RebuildMaterialFactors();
    std::vector<int> dfsStack_;             // scratch for UpdateWorldRecursive
    std::vector<XMFLOAT3> morphDelta_;
    uint64_t morphVersion_ = 0;
    std::vector<XMFLOAT4X4> skin_;
    float scale_ = 1.0f;
    XMFLOAT4X4 root_{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    std::unique_ptr<PhysicsWorld> physics_;
    bool physicsEnabled_ = false;
    int physicsMaxSubsteps_ = 10;   // Bullet substep cap per Step (see SetPhysicsMaxSubsteps)
    bool physicsResetPending_ = true;
    float physicsResetClock_ = 0.0f;        // the wind's gust clock after the pending reset (seconds)
    std::vector<XMFLOAT4X4> physicsPose_;   // scratch: animated bone worlds handed to physics
    std::vector<PhysicsWorld::BoneResult> physicsOut_;  // scratch: simulated bone worlds
    std::vector<int> physicsResult_;        // scratch: per bone, index into physicsOut_ or -1
    const std::vector<PhysicsWorld::BoneResult>* physicsPlayback_ = nullptr;
};

} // namespace mmdx
