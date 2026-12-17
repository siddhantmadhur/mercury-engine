// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/render_hooks.h"

#include <algorithm>

namespace Mercury {

RenderHooks& RenderHooks::Instance() {
  static RenderHooks instance;
  return instance;
}

int RenderHooks::AddPass(RenderPassEvent event, Callback callback) {
  if (!callback) return 0;
  const int id = next_id_++;
  entries_.push_back({id, event, std::move(callback)});
  return id;
}

int RenderHooks::AddPreRender(Callback callback) {
  return AddPass(RenderPassEvent::kBeforePostProcess, std::move(callback));
}

int RenderHooks::AddPostRender(Callback callback) {
  return AddPass(RenderPassEvent::kAfterUI, std::move(callback));
}

void RenderHooks::Remove(int id) {
  auto erase_from = [id](std::vector<Entry>& list) {
    list.erase(
        std::remove_if(list.begin(), list.end(),
                       [id](const Entry& entry) { return entry.id == id; }),
        list.end());
  };
  erase_from(entries_);
}

void RenderHooks::Invoke(RenderPassEvent event, RenderContext& ctx) const {
  const std::vector<Entry> snapshot = entries_;
  for (const Entry& entry : snapshot) {
    if (entry.event == event && entry.callback) {
      entry.callback(ctx);
    }
  }
}

size_t RenderHooks::GetPassCount(RenderPassEvent event) const {
  size_t count = 0;
  for (const Entry& entry : entries_) {
    if (entry.event == event) ++count;
  }
  return count;
}

void RenderHooks::Clear() { entries_.clear(); }

}  // namespace Mercury
