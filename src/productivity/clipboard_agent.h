#pragma once

#include "clipboard.h"

#include <memory>

namespace productivity::clipboard {

// First command-line argument of a process that must call runAgent() at once.
inline constexpr const char *kAgentArgument = "--clipboard-agent";

// True when this process is a LocalSystem service. Windows hides registered
// clipboard formats (HTML, RTF, PNG, ...) from such a process when another
// user's program placed them there, so it cannot use Manager directly.
bool runningAsSystem();

// Same contract as Manager, but the clipboard work runs in a separate process of
// the user who is logged in to this session. It starts this executable again
// with kAgentArgument, and starts it once more after the user logs off and on.
class AgentManager {
public:
  // asCurrentUser runs the agent with this process's own identity (for tests).
  explicit AgentManager(bool asCurrentUser = false);
  ~AgentManager();

  AgentManager(const AgentManager &) = delete;
  AgentManager &operator=(const AgentManager &) = delete;

  // Succeeds also when nobody is logged in yet. onThreadStart is not used:
  // the agent runs on the user's own desktop.
  bool start(SendCallback onLocalChange, DesktopSyncCallback onThreadStart = {},
             StartDiagnosticCallback onStartFailure = {},
             SendBufferCallback onLocalBuffer = {}, StartOptions options = {});
  void stop() noexcept;

  // True while an agent is watching the clipboard.
  bool running() const noexcept;
  bool applyRemote(std::uint32_t formatId, std::uint64_t totalBytes, int fd);
  bool applyRemoteBuffer(std::uint32_t format, std::vector<std::uint8_t> bytes);

  // Captures and applies count transfers that were handed over by or to the agent.
  Telemetry telemetry() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Runs the agent until the parent closes the pipe. Returns the process exit code.
int runAgent(int argc, char *argv[]);

} // namespace productivity::clipboard
