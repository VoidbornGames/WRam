#pragma once
#include <windows.h>

// Shared between the swap test and its recorder.
struct Progress {
    volatile LONG64 pages; // pages filled or checked so far
    volatile LONG recorder_ready;
};

Progress *open_progress();
void start_recorder(const char *dump_path); // returns once it is recording
int recorder(DWORD pid, const char *dump_path);
