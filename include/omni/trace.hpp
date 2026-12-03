#pragma once

#include "omni/runtime.hpp"

#include <iosfwd>
#include <string>

namespace omni {

// Strict projection to formal/specs/OmniDuplexRuntime.tla::Snapshot.
// Call outside real-time callbacks, at an owner-thread transition boundary.
// Implementation-only runtime identity is intentionally excluded from the model.
std::string snapshot_json(const Snapshot& snapshot);
void write_snapshot(std::ostream& output, const Snapshot& snapshot);
void write_model_config(std::ostream& output, const Config& config);

}  // namespace omni
