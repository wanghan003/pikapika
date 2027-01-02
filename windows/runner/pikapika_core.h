#ifndef RUNNER_PIKAPIKA_CORE_H_
#define RUNNER_PIKAPIKA_CORE_H_

#include <flutter/binary_messenger.h>
#include <windows.h>

// Loads pikapika.dll (built from pikapika-core/pikabridge) and wires the
// "method" / "flatEvent" / "network" channels used by the Dart layer.
void pikapika_core_register(HWND window, flutter::BinaryMessenger* messenger);

// Handles the window messages used to dispatch core events on the platform
// thread. Returns true when |message| was consumed.
bool pikapika_core_handle_message(UINT const message,
                                  WPARAM const wparam,
                                  LPARAM const lparam,
                                  LRESULT* result);

#endif  // RUNNER_PIKAPIKA_CORE_H_
