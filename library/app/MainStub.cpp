// SampleLibraryDudu.exe entry point. `--worker <role>` runs the worker side of the process boundary; otherwise the
// app runs (the portable JUCE shell replaces this console stub in WP7).
#include "worker/WorkerMain.h"
#include <cstdio>

int main (int argc, char** argv)
{
    if (sld::worker::isWorkerInvocation (argc, argv)) return sld::worker::workerMain (argc, argv);
    std::printf ("Sample Library Dudu 0.0.1 (L0a foundation build)\n");
    return 0;
}
