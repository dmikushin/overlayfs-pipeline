// SPDX-License-Identifier: GPL-2.0-or-later
//
// Client of a folder's agent channel (folder_agent.go agentClient).
#pragma once

namespace ws::agent {

/// `workspaced agent OP ...`: sends exactly one request to
/// $BUILD_SNAPSHOTTER_AGENT (or /run/agent.sock).
int main(int argc, char **argv);

} // namespace ws::agent
