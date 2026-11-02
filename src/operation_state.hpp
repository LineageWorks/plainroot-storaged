#pragma once

#include <cstdint>

namespace plainroot::storaged::detail {

enum class OperationKind : uint8_t {
  mount,
  unmount,
};

enum class OperationState : uint8_t {
  accepted,
  authorizing,
  refreshing_snapshot,
  validating,
  starting_unit,
  awaiting_job,
  reconciling,
  succeeded,
  failed,
  cancelled,
  indeterminate,
};

enum class OperationError : uint8_t {
  none,
  invalid_request,
  authorization_denied,
  incomplete_snapshot,
  stale_entity,
  unsupported_filesystem,
  already_mounted,
  mount_not_owned,
  busy,
  systemd_failed,
  cancelled,
  authorization_unavailable,
  catalog_failed,
  outcome_unknown,
  mountpoint_unavailable,
};

struct OperationStatus {
  OperationKind kind = OperationKind::mount;
  OperationState state = OperationState::accepted;
  OperationError error = OperationError::none;
  uint64_t object_revision = 0;
};

constexpr bool operation_state_is_terminal(OperationState state) {
  return state == OperationState::succeeded ||
         state == OperationState::failed ||
         state == OperationState::cancelled ||
         state == OperationState::indeterminate;
}

constexpr bool operation_state_can_transition(OperationState from,
                                               OperationState to) {
  if (operation_state_is_terminal(from) || from == to)
    return false;

  switch (from) {
  case OperationState::accepted:
    return to == OperationState::authorizing ||
           to == OperationState::failed || to == OperationState::cancelled;
  case OperationState::authorizing:
    return to == OperationState::refreshing_snapshot ||
           to == OperationState::failed || to == OperationState::cancelled;
  case OperationState::refreshing_snapshot:
    return to == OperationState::validating ||
           to == OperationState::failed || to == OperationState::cancelled;
  case OperationState::validating:
    return to == OperationState::starting_unit ||
           to == OperationState::failed || to == OperationState::cancelled;
  case OperationState::starting_unit:
    return to == OperationState::awaiting_job ||
           to == OperationState::reconciling || to == OperationState::failed ||
           to == OperationState::indeterminate;
  case OperationState::awaiting_job:
    return to == OperationState::reconciling ||
           to == OperationState::indeterminate;
  case OperationState::reconciling:
    return to == OperationState::succeeded || to == OperationState::failed ||
           to == OperationState::indeterminate;
  case OperationState::succeeded:
  case OperationState::failed:
  case OperationState::cancelled:
  case OperationState::indeterminate:
    return false;
  }
  return false;
}

constexpr bool transition_operation(OperationStatus *operation,
                                    OperationState next,
                                    OperationError error =
                                        OperationError::none) {
  if (operation == nullptr ||
      !operation_state_can_transition(operation->state, next))
    return false;

  if (!operation_state_is_terminal(next) && error != OperationError::none)
    return false;
  if (next == OperationState::succeeded && error != OperationError::none)
    return false;
  if (next == OperationState::failed && error == OperationError::none)
    return false;
  if (next == OperationState::cancelled && error != OperationError::cancelled)
    return false;
  if (next == OperationState::indeterminate &&
      error != OperationError::outcome_unknown)
    return false;

  operation->state = next;
  operation->error = error;
  return true;
}

} // namespace plainroot::storaged::detail
