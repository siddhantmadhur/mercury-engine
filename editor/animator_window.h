// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * animator_window.h
 *
 * Controller for editing a .manim Animator Controller visually:
 *   - Parameters (float, int, bool, trigger)
 *   - Layers (weight, override/additive blending)
 *   - State machine node graph (Entry, Any State, States, Transitions)
 *   - Blend trees (1D, 2D Simple/Freeform/Cartesian) and clip assignments
 *   - Model metadata (model asset, root motion node, per-clip looping)
 */
#ifndef MERCURY_EDITOR_ANIMATOR_WINDOW_H
#define MERCURY_EDITOR_ANIMATOR_WINDOW_H

#include <cstdint>
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <vector>

#include "animation/animator_controller.h"
#include "console.h"
#include "project/project.h"
#include "properties/model.h"

namespace Mercury {

class AnimatorWindow {
 public:
  struct Selection {
    enum class Kind { kNone, kState, kTransition, kEntry, kAnyState };
    Kind kind = Kind::kNone;
    int index = -1;  // state or transition index within the selected layer
    bool operator==(const Selection&) const = default;
  };

  explicit AnimatorWindow(Console& console);

  void SetProject(std::shared_ptr<Project> project);

  bool Open(const std::string& res_path);
  void Close();
  bool IsOpen() const { return !path_.empty(); }
  const std::string& path() const { return path_; }
  bool IsDirty() const { return dirty_; }
  bool Save();

  void Undo();
  void Redo();
  bool CanUndo() const { return !undo_.empty(); }
  bool CanRedo() const { return !redo_.empty(); }

  void BeginEdit();
  void CommitEdit();

  uint64_t StateRevision() const { return state_revision_; }

  const AnimatorController& Controller() const { return controller_; }
  const std::vector<std::string>& Warnings() const { return warnings_; }

  // Model introspection (clips and bone/node names from the assigned model).
  const std::vector<std::string>& AvailableClips() const {
    return available_clips_;
  }
  const std::vector<std::string>& AvailableNodes() const {
    return available_nodes_;
  }
  void RefreshModelInfo();

  int SelectedLayerIndex() const { return layer_; }
  const AnimatorLayer* SelectedLayer() const;
  void SelectLayer(int index);

  const Selection& CurrentSelection() const { return selection_; }
  void Select(Selection selection);

  // --- Model settings ---
  void SetModel(const std::string& model_res_path);
  void SetRootMotionNode(const std::string& node_name);
  void SetLoopAll(bool loop_all);
  void SetClipLooping(const std::string& clip_name, bool looping);

  // --- Parameters ---
  int AddParameter(AnimatorParameter::Type type, std::string name = "");
  bool RenameParameter(int index, const std::string& new_name);
  void SetParameterType(int index, AnimatorParameter::Type type);
  void SetParameterDefault(int index, float value, bool coalesced = false);
  void MoveParameter(int index, int delta);
  void RemoveParameter(int index);

  // --- Layers ---
  int AddLayer(std::string name = "");
  bool RenameLayer(int index, const std::string& new_name);
  void SetLayerWeight(int index, float weight, bool coalesced = false);
  void SetLayerAdditive(int index, bool additive);
  void MoveLayer(int index, int delta);
  void RemoveLayer(int index);

  // --- Graph positions & layout ---
  glm::vec2 StatePos(int layer_idx, int state_idx) const;
  glm::vec2 EntryPos(int layer_idx) const;
  glm::vec2 AnyStatePos(int layer_idx) const;
  void SetStatePos(int layer_idx, int state_idx, glm::vec2 pos,
                   bool coalesced = false);
  void SetEntryPos(int layer_idx, glm::vec2 pos, bool coalesced = false);
  void SetAnyStatePos(int layer_idx, glm::vec2 pos, bool coalesced = false);
  void AutoLayout(int layer_idx);

  // --- States ---
  int AddState(int layer_idx, std::string name, glm::vec2 pos,
               AnimatorState::Blend blend = AnimatorState::Blend::kClip);
  int DuplicateState(int layer_idx, int state_idx);
  bool RenameState(int layer_idx, int state_idx, const std::string& new_name);
  void SetDefaultState(int layer_idx, int state_idx);
  void RemoveState(int layer_idx, int state_idx);
  void SetStateSpeed(int layer_idx, int state_idx, float speed,
                     bool coalesced = false);
  void SetStateSpeedParameter(int layer_idx, int state_idx,
                              const std::string& param);
  void SetStateClip(int layer_idx, int state_idx, const std::string& clip);
  void SetStateBlend(int layer_idx, int state_idx, AnimatorState::Blend blend);
  void SetStateParameter(int layer_idx, int state_idx,
                         const std::string& param);
  void SetStateParameterY(int layer_idx, int state_idx,
                          const std::string& param);

  // --- Blend tree motions ---
  int AddBlendMotion(int layer_idx, int state_idx,
                     const std::string& clip = "");
  void RemoveBlendMotion(int layer_idx, int state_idx, int motion_idx);
  void SetBlendMotionClip(int layer_idx, int state_idx, int motion_idx,
                          const std::string& clip);
  void SetBlendMotionThreshold(int layer_idx, int state_idx, int motion_idx,
                               float threshold, bool coalesced = false);
  void SetBlendMotionPosition(int layer_idx, int state_idx, int motion_idx,
                              glm::vec2 position, bool coalesced = false);
  void SetBlendMotionTimeScale(int layer_idx, int state_idx, int motion_idx,
                               float time_scale, bool coalesced = false);

  // --- Transitions & conditions ---
  // `from == -1` creates an Any State transition.
  int AddTransition(int layer_idx, int from, int to);
  void RemoveTransition(int layer_idx, int trans_idx);
  void MoveTransition(int layer_idx, int trans_idx, int delta);
  void SetTransitionDuration(int layer_idx, int trans_idx, float duration,
                             bool coalesced = false);
  void SetTransitionFixedDuration(int layer_idx, int trans_idx, bool fixed);
  void SetTransitionOffset(int layer_idx, int trans_idx, float offset,
                           bool coalesced = false);
  void SetTransitionHasExitTime(int layer_idx, int trans_idx,
                                bool has_exit_time);
  void SetTransitionExitTime(int layer_idx, int trans_idx, float exit_time,
                             bool coalesced = false);
  int AddCondition(int layer_idx, int trans_idx);
  void RemoveCondition(int layer_idx, int trans_idx, int cond_idx);
  void SetConditionParameter(int layer_idx, int trans_idx, int cond_idx,
                             const std::string& param);
  void SetConditionMode(int layer_idx, int trans_idx, int cond_idx,
                        AnimatorCondition::Mode mode);
  void SetConditionThreshold(int layer_idx, int trans_idx, int cond_idx,
                             float threshold, bool coalesced = false);

  void DeleteSelected();
  void DuplicateSelected();

  static const char* ParamTypeLabel(AnimatorParameter::Type type);
  static const char* BlendModeLabel(AnimatorState::Blend blend);
  static const char* ConditionModeLabel(AnimatorCondition::Mode mode);
  static bool IsModeValidForParam(AnimatorParameter::Type type,
                                  AnimatorCondition::Mode mode);

 private:
  AnimatorLayer* MutableLayer(int layer_idx);
  void EnsureLayerDefaults();
  void EnsurePositionsInitialized(int layer_idx);
  void RecomputeWarnings();
  void Checkpoint();
  void MarkChanged(bool coalesced = false);
  std::string UniqueParamName(const std::string& base) const;
  std::string UniqueLayerName(const std::string& base) const;
  std::string UniqueStateName(int layer_idx, const std::string& base) const;
  const AnimatorParameter* FindParam(std::string_view name) const;
  static AnimatorCondition::Mode DefaultModeForParam(
      const AnimatorParameter* param);

  Console& console_;
  std::shared_ptr<Project> project_;

  std::string path_;
  AnimatorController controller_;
  bool dirty_ = false;
  int layer_ = 0;
  Selection selection_;
  std::vector<std::string> warnings_;

  std::string loaded_model_path_;
  std::vector<std::string> available_clips_;
  std::vector<std::string> available_nodes_;

  struct Snapshot {
    AnimatorController controller;
    int layer = 0;
    Selection selection;
  };
  std::vector<Snapshot> undo_;
  std::vector<Snapshot> redo_;
  Snapshot last_committed_;
  bool edit_open_ = false;
  bool edit_dirty_ = false;
  uint64_t state_revision_ = 1;
};

}  // namespace Mercury

#endif  // MERCURY_EDITOR_ANIMATOR_WINDOW_H
