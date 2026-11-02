#include "operation_state.hpp"

#include <cstdio>

namespace {

#define CHECK(expression)                                                      \
  do {                                                                         \
    if (!(expression)) {                                                       \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                   #expression);                                              \
      return 1;                                                                \
    }                                                                          \
  } while (false)

} // namespace

int main() {
  using namespace plainroot::storaged::detail;

  OperationStatus mount{};
  mount.kind = OperationKind::mount;
  CHECK(transition_operation(&mount, OperationState::authorizing));
  CHECK(transition_operation(&mount, OperationState::refreshing_snapshot));
  CHECK(transition_operation(&mount, OperationState::validating));
  CHECK(transition_operation(&mount, OperationState::starting_unit));
  CHECK(!transition_operation(&mount, OperationState::cancelled,
                             OperationError::cancelled));
  CHECK(transition_operation(&mount, OperationState::awaiting_job));
  CHECK(!transition_operation(&mount, OperationState::cancelled,
                             OperationError::cancelled));
  CHECK(transition_operation(&mount, OperationState::reconciling));
  CHECK(transition_operation(&mount, OperationState::succeeded));
  CHECK(operation_state_is_terminal(mount.state));
  CHECK(!transition_operation(&mount, OperationState::failed,
                             OperationError::systemd_failed));

  OperationStatus cancelled{};
  CHECK(transition_operation(&cancelled, OperationState::cancelled,
                             OperationError::cancelled));
  CHECK(cancelled.error == OperationError::cancelled);

  OperationStatus failed{};
  CHECK(transition_operation(&failed, OperationState::authorizing));
  CHECK(!transition_operation(&failed, OperationState::failed));
  CHECK(transition_operation(&failed, OperationState::failed,
                             OperationError::authorization_denied));

  OperationStatus uncertain{};
  CHECK(transition_operation(&uncertain, OperationState::authorizing));
  CHECK(transition_operation(&uncertain, OperationState::refreshing_snapshot));
  CHECK(transition_operation(&uncertain, OperationState::validating));
  CHECK(transition_operation(&uncertain, OperationState::starting_unit));
  CHECK(transition_operation(&uncertain, OperationState::indeterminate,
                             OperationError::outcome_unknown));

  OperationStatus unmount{};
  unmount.kind = OperationKind::unmount;
  CHECK(transition_operation(&unmount, OperationState::authorizing));
  CHECK(!transition_operation(&unmount, OperationState::awaiting_job));

  std::puts("plainroot-storaged operation state transitions: passed");
  return 0;
}
