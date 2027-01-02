#ifndef RUNNER_PIKAPIKA_CORE_PLUGIN_H_
#define RUNNER_PIKAPIKA_CORE_PLUGIN_H_

#include <flutter_linux/flutter_linux.h>

// Loads libpikapika.so (built from pikapika-core/pikabridge) and wires the
// "method" / "flatEvent" / "network" channels used by the Dart layer.
void pikapika_core_plugin_register(FlView* view, GtkWindow* window);

#endif  // RUNNER_PIKAPIKA_CORE_PLUGIN_H_
