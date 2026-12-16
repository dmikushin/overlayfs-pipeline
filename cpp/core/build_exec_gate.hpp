// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace ws {

/// Go buildExecGate (main.go:1081-1096): FD 3 carries one byte from the mount
/// worker after it enters the build namespace; only then does this process exec
/// the requested command. Returns an exit status only for its own refusal or
/// exec failure.
int build_exec_gate_main(int argc, char **argv);

} // namespace ws
