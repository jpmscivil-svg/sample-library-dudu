// `SampleLibraryDudu --worker <role> [--scratch <dir>]`: the worker side of the process boundary (N01 §3).
// Reads request frames from stdin, writes progress / result frames to stdout. All untrusted parsing happens here.
#pragma once

namespace sld::worker
{
// Returns the process exit code. Exit code kExitLimit means "a memory limit was hit".
int workerMain (int argc, char** argv);
constexpr int kExitLimit = 77;
bool isWorkerInvocation (int argc, char** argv);
} // namespace sld::worker
