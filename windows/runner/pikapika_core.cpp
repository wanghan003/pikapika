#include "pikapika_core.h"

#include <flutter/encodable_value.h>
#include <flutter/event_channel.h>
#include <flutter/event_sink.h>
#include <flutter/event_stream_handler_functions.h>
#include <flutter/method_call.h>
#include <flutter/method_channel.h>
#include <flutter/method_result.h>
#include <flutter/standard_method_codec.h>

#include <functional>
#include <memory>
#include <string>

namespace {

// C ABI exported by pikapika-core/pikabridge (built as pikapika.dll).
using PikaInitFn = void (*)(const char* dir);
using PikaAppHomeDirFn = char* (*)();
using PikaFlatInvokeFn = char* (*)(const char* method, const char* params);
using PikaLastErrorFn = char* (*)();
using PikaFreeStringFn = void (*)(char* string);
using PikaEventCallback = void (*)(const char* message);
using PikaSetEventCallbackFn = void (*)(PikaEventCallback callback);

constexpr UINT kCoreEventMessage = WM_APP + 0x501;

HMODULE g_module = nullptr;
PikaInitFn g_init = nullptr;
PikaFlatInvokeFn g_flat_invoke = nullptr;
PikaLastErrorFn g_last_error = nullptr;
PikaFreeStringFn g_free_string = nullptr;
PikaSetEventCallbackFn g_set_event_callback = nullptr;
std::string g_data_dir;
HWND g_window = nullptr;
std::unique_ptr<flutter::EventSink<flutter::EncodableValue>> g_event_sink;

std::wstring ExecutableDir() {
  wchar_t buffer[MAX_PATH];
  DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
  std::wstring path(buffer, length);
  size_t pos = path.find_last_of(L"\\/");
  return pos == std::wstring::npos ? L"." : path.substr(0, pos);
}

std::string WideToUtf8(const std::wstring& text) {
  if (text.empty()) {
    return std::string();
  }
  int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                 static_cast<int>(text.size()), nullptr, 0,
                                 nullptr, nullptr);
  if (size <= 0) {
    return std::string();
  }
  std::string result(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                      static_cast<int>(text.size()), &result[0], size, nullptr,
                      nullptr);
  return result;
}

void OnCoreEvent(const char* message) {
  auto* event = new std::string(message != nullptr ? message : "");
  if (!PostMessageW(g_window, kCoreEventMessage, 0,
                    reinterpret_cast<LPARAM>(event))) {
    delete event;
  }
}

void LoadCore() {
  std::wstring dir = ExecutableDir();
  std::wstring lib_path = dir + L"\\pikapika.dll";
  g_module = LoadLibraryW(lib_path.c_str());
  if (g_module == nullptr) {
    return;
  }
  g_init = reinterpret_cast<PikaInitFn>(GetProcAddress(g_module, "PikaInit"));
  g_flat_invoke = reinterpret_cast<PikaFlatInvokeFn>(
      GetProcAddress(g_module, "PikaFlatInvoke"));
  g_last_error =
      reinterpret_cast<PikaLastErrorFn>(GetProcAddress(g_module, "PikaLastError"));
  g_free_string = reinterpret_cast<PikaFreeStringFn>(
      GetProcAddress(g_module, "PikaFreeString"));
  g_set_event_callback = reinterpret_cast<PikaSetEventCallbackFn>(
      GetProcAddress(g_module, "PikaSetEventCallback"));
  if (g_init == nullptr || g_flat_invoke == nullptr ||
      g_free_string == nullptr) {
    FreeLibrary(g_module);
    g_module = nullptr;
    g_init = nullptr;
    g_flat_invoke = nullptr;
    g_last_error = nullptr;
    g_free_string = nullptr;
    g_set_event_callback = nullptr;
  }
}

std::string LastCoreError(const char* fallback) {
  if (g_last_error != nullptr) {
    char* error = g_last_error();
    if (error != nullptr) {
      std::string message(error);
      g_free_string(error);
      if (!message.empty()) {
        return message;
      }
    }
  }
  return std::string(fallback);
}

void HandleFlatInvoke(
    const flutter::MethodCall<flutter::EncodableValue>& call,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  if (g_flat_invoke == nullptr) {
    result->Error("flatInvoke", LastCoreError("pikapika core library not loaded"));
    return;
  }
  const auto* args = std::get_if<flutter::EncodableMap>(call.arguments());
  if (args == nullptr) {
    result->Error("flatInvoke", "params error");
    return;
  }
  auto method_it = args->find(flutter::EncodableValue("method"));
  auto params_it = args->find(flutter::EncodableValue("params"));
  if (method_it == args->end() || params_it == args->end()) {
    result->Error("flatInvoke", "params error");
    return;
  }
  const auto* method = std::get_if<std::string>(&method_it->second);
  const auto* params = std::get_if<std::string>(&params_it->second);
  if (method == nullptr || params == nullptr) {
    result->Error("flatInvoke", "params error");
    return;
  }
  char* response = g_flat_invoke(method->c_str(), params->c_str());
  if (response == nullptr) {
    result->Error("flatInvoke", LastCoreError("flatInvoke failed"));
    return;
  }
  std::string value(response);
  g_free_string(response);
  result->Success(flutter::EncodableValue(value));
}

void HandleMethodCall(
    const flutter::MethodCall<flutter::EncodableValue>& call,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  const std::string& name = call.method_name();
  if (name == "flatInvoke") {
    HandleFlatInvoke(call, std::move(result));
  } else if (name == "dataLocal") {
    result->Success(flutter::EncodableValue(g_data_dir));
  } else if (name == "migrate") {
    result->Success();
  } else if (name == "verifyAuthentication") {
    result->Success(flutter::EncodableValue(true));
  } else if (name == "fontList") {
    result->Success(flutter::EncodableValue(flutter::EncodableList()));
  } else if (name == "setFullScreen") {
    const auto* full = std::get_if<bool>(call.arguments());
    if (g_window != nullptr) {
      ShowWindow(g_window, full != nullptr && *full ? SW_MAXIMIZE : SW_RESTORE);
    }
    result->Success();
  } else if (name == "closeWindow") {
    if (g_window != nullptr) {
      PostMessageW(g_window, WM_CLOSE, 0, 0);
    }
    result->Success();
  } else {
    result->NotImplemented();
  }
}

void HandleNetworkCall(
    const flutter::MethodCall<flutter::EncodableValue>& call,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  const std::string& name = call.method_name();
  if (name == "getNetworkType") {
    result->Success(flutter::EncodableValue("wifi"));
  } else if (name == "getIsMobile") {
    result->Success(flutter::EncodableValue(false));
  } else {
    result->NotImplemented();
  }
}

}  // namespace

void pikapika_core_register(HWND window, flutter::BinaryMessenger* messenger) {
  g_window = window;
  std::wstring dir = ExecutableDir() + L"\\data";
  CreateDirectoryW(dir.c_str(), nullptr);
  g_data_dir = WideToUtf8(dir);

  LoadCore();
  if (g_init != nullptr) {
    g_init(g_data_dir.c_str());
  }
  if (g_set_event_callback != nullptr) {
    g_set_event_callback(OnCoreEvent);
  }

  auto* method_channel = new flutter::MethodChannel<flutter::EncodableValue>(
      messenger, "method", &flutter::StandardMethodCodec::GetInstance());
  method_channel->SetMethodCallHandler(HandleMethodCall);

  auto* network_channel = new flutter::MethodChannel<flutter::EncodableValue>(
      messenger, "network", &flutter::StandardMethodCodec::GetInstance());
  network_channel->SetMethodCallHandler(HandleNetworkCall);

  auto* event_channel = new flutter::EventChannel<flutter::EncodableValue>(
      messenger, "flatEvent", &flutter::StandardMethodCodec::GetInstance());
  event_channel->SetStreamHandler(
      std::make_unique<flutter::StreamHandlerFunctions<flutter::EncodableValue>>(
          [](const flutter::EncodableValue* arguments,
             std::unique_ptr<flutter::EventSink<flutter::EncodableValue>>&&
                 events)
              -> std::unique_ptr<
                  flutter::StreamHandlerError<flutter::EncodableValue>> {
            g_event_sink = std::move(events);
            return nullptr;
          },
          [](const flutter::EncodableValue* arguments)
              -> std::unique_ptr<
                  flutter::StreamHandlerError<flutter::EncodableValue>> {
            g_event_sink.reset();
            return nullptr;
          }));
}

bool pikapika_core_handle_message(UINT const message,
                                  WPARAM const wparam,
                                  LPARAM const lparam,
                                  LRESULT* result) {
  (void)wparam;
  if (message != kCoreEventMessage) {
    return false;
  }
  std::unique_ptr<std::string> event(reinterpret_cast<std::string*>(lparam));
  if (g_event_sink != nullptr && event != nullptr) {
    g_event_sink->Success(flutter::EncodableValue(*event));
  }
  *result = 0;
  return true;
}
