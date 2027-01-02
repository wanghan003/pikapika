#include "pikapika_core_plugin.h"

#include <dlfcn.h>
#include <glib.h>
#include <gtk/gtk.h>

#include <cstring>
#include <deque>
#include <mutex>
#include <string>

// C ABI exported by pikapika-core/pikabridge (built as libpikapika.so).
typedef void (*PikaInitFn)(const char* dir);
typedef char* (*PikaAppHomeDirFn)();
typedef char* (*PikaFlatInvokeFn)(const char* method, const char* params);
typedef char* (*PikaLastErrorFn)();
typedef void (*PikaFreeStringFn)(char* string);
typedef void (*PikaEventCallback)(const char* message);
typedef void (*PikaSetEventCallbackFn)(PikaEventCallback callback);

namespace {

struct PikaCoreApi {
  void* handle = nullptr;
  PikaInitFn init = nullptr;
  PikaAppHomeDirFn app_home_dir = nullptr;
  PikaFlatInvokeFn flat_invoke = nullptr;
  PikaLastErrorFn last_error = nullptr;
  PikaFreeStringFn free_string = nullptr;
  PikaSetEventCallbackFn set_event_callback = nullptr;
};

PikaCoreApi g_core;
std::string g_data_dir;
GtkWindow* g_window = nullptr;
FlEventChannel* g_event_channel = nullptr;
gboolean g_event_listening = FALSE;
std::mutex g_event_mutex;
std::deque<std::string> g_pending_events;
gboolean g_flush_scheduled = FALSE;

gboolean FlushCoreEvents(gpointer user_data) {
  (void)user_data;
  std::deque<std::string> events;
  {
    std::lock_guard<std::mutex> lock(g_event_mutex);
    events.swap(g_pending_events);
    g_flush_scheduled = FALSE;
  }
  if (g_event_channel == nullptr || !g_event_listening) {
    return G_SOURCE_REMOVE;
  }
  for (const std::string& message : events) {
    g_autoptr(FlValue) event = fl_value_new_string(message.c_str());
    fl_event_channel_send(g_event_channel, event, nullptr, nullptr);
  }
  return G_SOURCE_REMOVE;
}

// Called from a Go goroutine, marshal to the GLib main loop.
void OnCoreEvent(const char* message) {
  {
    std::lock_guard<std::mutex> lock(g_event_mutex);
    g_pending_events.emplace_back(message != nullptr ? message : "");
    if (g_flush_scheduled) {
      return;
    }
    g_flush_scheduled = TRUE;
  }
  g_idle_add(FlushCoreEvents, nullptr);
}

FlMethodErrorResponse* OnEventListen(FlEventChannel* channel,
                                     FlValue* args,
                                     gpointer user_data) {
  (void)channel;
  (void)args;
  (void)user_data;
  g_event_listening = TRUE;
  return nullptr;
}

FlMethodErrorResponse* OnEventCancel(FlEventChannel* channel,
                                     FlValue* args,
                                     gpointer user_data) {
  (void)channel;
  (void)args;
  (void)user_data;
  g_event_listening = FALSE;
  return nullptr;
}

std::string ExecutableDir() {
  g_autofree gchar* exe = g_file_read_link("/proc/self/exe", nullptr);
  if (exe == nullptr) {
    return "";
  }
  g_autofree gchar* dir = g_path_get_dirname(exe);
  return std::string(dir);
}

void LoadCore() {
  std::string dir = ExecutableDir();
  std::string candidates[] = {
      dir + "/lib/libpikapika.so",
      dir + "/../lib/libpikapika.so",
      dir + "/libpikapika.so",
  };
  for (const std::string& path : candidates) {
    if (g_core.handle != nullptr) {
      break;
    }
    g_core.handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  }
  if (g_core.handle == nullptr) {
    g_warning("pikapika core library not found: %s", dlerror());
    return;
  }
  g_core.init = reinterpret_cast<PikaInitFn>(dlsym(g_core.handle, "PikaInit"));
  g_core.app_home_dir =
      reinterpret_cast<PikaAppHomeDirFn>(dlsym(g_core.handle, "PikaAppHomeDir"));
  g_core.flat_invoke =
      reinterpret_cast<PikaFlatInvokeFn>(dlsym(g_core.handle, "PikaFlatInvoke"));
  g_core.last_error =
      reinterpret_cast<PikaLastErrorFn>(dlsym(g_core.handle, "PikaLastError"));
  g_core.free_string =
      reinterpret_cast<PikaFreeStringFn>(dlsym(g_core.handle, "PikaFreeString"));
  g_core.set_event_callback = reinterpret_cast<PikaSetEventCallbackFn>(
      dlsym(g_core.handle, "PikaSetEventCallback"));
  if (g_core.init == nullptr || g_core.flat_invoke == nullptr ||
      g_core.free_string == nullptr) {
    g_warning("pikapika core library is missing required symbols");
    dlclose(g_core.handle);
    g_core = PikaCoreApi();
    return;
  }
}

void RespondCoreError(FlMethodCall* method_call, const char* fallback) {
  std::string message = fallback;
  if (g_core.last_error != nullptr) {
    char* err = g_core.last_error();
    if (err != nullptr) {
      if (err[0] != '\0') {
        message = err;
      }
      g_core.free_string(err);
    }
  }
  fl_method_call_respond_error(method_call, "flatInvoke", message.c_str(),
                               nullptr, nullptr);
}

void HandleFlatInvoke(FlMethodCall* method_call, FlValue* args) {
  if (g_core.flat_invoke == nullptr) {
    RespondCoreError(method_call, "pikapika core library not loaded");
    return;
  }
  if (args == nullptr || fl_value_get_type(args) != FL_VALUE_TYPE_MAP) {
    fl_method_call_respond_error(method_call, "flatInvoke", "params error",
                                 nullptr, nullptr);
    return;
  }
  FlValue* method = fl_value_lookup_string(args, "method");
  FlValue* params = fl_value_lookup_string(args, "params");
  if (method == nullptr || fl_value_get_type(method) != FL_VALUE_TYPE_STRING ||
      params == nullptr || fl_value_get_type(params) != FL_VALUE_TYPE_STRING) {
    fl_method_call_respond_error(method_call, "flatInvoke", "params error",
                                 nullptr, nullptr);
    return;
  }
  char* result =
      g_core.flat_invoke(fl_value_get_string(method), fl_value_get_string(params));
  if (result == nullptr) {
    RespondCoreError(method_call, "flatInvoke failed");
    return;
  }
  g_autoptr(FlValue) value = fl_value_new_string(result);
  g_core.free_string(result);
  fl_method_call_respond_success(method_call, value, nullptr);
}

void HandleMethodCall(FlMethodChannel* channel,
                      FlMethodCall* method_call,
                      gpointer user_data) {
  (void)channel;
  (void)user_data;
  const gchar* name = fl_method_call_get_name(method_call);
  FlValue* args = fl_method_call_get_args(method_call);
  if (strcmp(name, "flatInvoke") == 0) {
    HandleFlatInvoke(method_call, args);
  } else if (strcmp(name, "dataLocal") == 0) {
    g_autoptr(FlValue) value = fl_value_new_string(g_data_dir.c_str());
    fl_method_call_respond_success(method_call, value, nullptr);
  } else if (strcmp(name, "migrate") == 0) {
    g_autoptr(FlValue) value = fl_value_new_null();
    fl_method_call_respond_success(method_call, value, nullptr);
  } else if (strcmp(name, "verifyAuthentication") == 0) {
    g_autoptr(FlValue) value = fl_value_new_bool(TRUE);
    fl_method_call_respond_success(method_call, value, nullptr);
  } else if (strcmp(name, "fontList") == 0) {
    g_autoptr(FlValue) value = fl_value_new_list();
    fl_method_call_respond_success(method_call, value, nullptr);
  } else if (strcmp(name, "setFullScreen") == 0) {
    gboolean full = args != nullptr &&
                    fl_value_get_type(args) == FL_VALUE_TYPE_BOOL &&
                    fl_value_get_bool(args);
    if (g_window != nullptr) {
      if (full) {
        gtk_window_fullscreen(g_window);
      } else {
        gtk_window_unfullscreen(g_window);
      }
    }
    g_autoptr(FlValue) value = fl_value_new_null();
    fl_method_call_respond_success(method_call, value, nullptr);
  } else if (strcmp(name, "closeWindow") == 0) {
    if (g_window != nullptr) {
      gtk_window_close(g_window);
    }
    g_autoptr(FlValue) value = fl_value_new_null();
    fl_method_call_respond_success(method_call, value, nullptr);
  } else {
    fl_method_call_respond_not_implemented(method_call, nullptr);
  }
}

void HandleNetworkCall(FlMethodChannel* channel,
                       FlMethodCall* method_call,
                       gpointer user_data) {
  (void)channel;
  (void)user_data;
  const gchar* name = fl_method_call_get_name(method_call);
  if (strcmp(name, "getNetworkType") == 0) {
    g_autoptr(FlValue) value = fl_value_new_string("wifi");
    fl_method_call_respond_success(method_call, value, nullptr);
  } else if (strcmp(name, "getIsMobile") == 0) {
    g_autoptr(FlValue) value = fl_value_new_bool(FALSE);
    fl_method_call_respond_success(method_call, value, nullptr);
  } else {
    fl_method_call_respond_not_implemented(method_call, nullptr);
  }
}

}  // namespace

void pikapika_core_plugin_register(FlView* view, GtkWindow* window) {
  g_window = window;

  // Data directory matches the historical go-flutter runner (~/.pikapika).
  g_autofree gchar* data_dir =
      g_build_filename(g_get_home_dir(), ".pikapika", nullptr);
  g_mkdir_with_parents(data_dir, 0700);
  g_data_dir = data_dir;

  LoadCore();
  if (g_core.init != nullptr) {
    g_core.init(g_data_dir.c_str());
  }
  if (g_core.set_event_callback != nullptr) {
    g_core.set_event_callback(OnCoreEvent);
  }

  FlEngine* engine = fl_view_get_engine(view);
  FlBinaryMessenger* messenger = fl_engine_get_binary_messenger(engine);

  FlMethodChannel* method_channel =
      fl_method_channel_new(messenger, "method",
                            FL_METHOD_CODEC(fl_standard_method_codec_new()));
  fl_method_channel_set_method_call_handler(method_channel, HandleMethodCall,
                                            nullptr, nullptr);

  FlMethodChannel* network_channel =
      fl_method_channel_new(messenger, "network",
                            FL_METHOD_CODEC(fl_standard_method_codec_new()));
  fl_method_channel_set_method_call_handler(network_channel, HandleNetworkCall,
                                            nullptr, nullptr);

  g_event_channel = fl_event_channel_new(
      messenger, "flatEvent", FL_METHOD_CODEC(fl_standard_method_codec_new()));
  fl_event_channel_set_stream_handlers(g_event_channel, OnEventListen,
                                       OnEventCancel, nullptr, nullptr);
}
