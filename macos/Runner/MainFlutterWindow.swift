import Cocoa
import Darwin
import FlutterMacOS

// C ABI exported by pikapika-core/pikabridge (built as libpikapika.dylib).
typealias PikaInitFn = @convention(c) (UnsafePointer<CChar>?) -> Void
typealias PikaAppHomeDirFn = @convention(c) () -> UnsafeMutablePointer<CChar>?
typealias PikaFlatInvokeFn = @convention(c) (UnsafePointer<CChar>?, UnsafePointer<CChar>?) -> UnsafeMutablePointer<CChar>?
typealias PikaLastErrorFn = @convention(c) () -> UnsafeMutablePointer<CChar>?
typealias PikaFreeStringFn = @convention(c) (UnsafeMutablePointer<CChar>?) -> Void
typealias PikaEventCallback = @convention(c) (UnsafePointer<CChar>?) -> Void
typealias PikaSetEventCallbackFn = @convention(c) (PikaEventCallback?) -> Void

private func pikaOnEvent(_ message: UnsafePointer<CChar>?) {
  let text = message != nil ? String(cString: message!) : ""
  DispatchQueue.main.async {
    PikaEventStreamHandler.shared.emit(text)
  }
}

final class PikaEventStreamHandler: NSObject, FlutterStreamHandler {
  static let shared = PikaEventStreamHandler()

  private var sink: FlutterEventSink?

  func onListen(withArguments arguments: Any?, eventSink events: @escaping FlutterEventSink) -> FlutterError? {
    sink = events
    return nil
  }

  func onCancel(withArguments arguments: Any?) -> FlutterError? {
    sink = nil
    return nil
  }

  func emit(_ message: String) {
    sink?(message)
  }
}

final class PikapikaCore {
  static let shared = PikapikaCore()

  private(set) var dataDir: String = ""
  private var handle: UnsafeMutableRawPointer?
  private var flatInvokeFn: PikaFlatInvokeFn?
  private var lastErrorFn: PikaLastErrorFn?
  private var freeStringFn: PikaFreeStringFn?

  func start() {
    let fileManager = FileManager.default
    let baseDir = fileManager.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
        ?? URL(fileURLWithPath: NSHomeDirectory()).appendingPathComponent("Library/Application Support")
    let dir = baseDir.appendingPathComponent("pikapika").path
    try? fileManager.createDirectory(atPath: dir, withIntermediateDirectories: true)
    dataDir = dir

    loadLibrary()
    if let initFn = symbol("PikaInit", as: PikaInitFn.self) {
      dir.withCString { initFn($0) }
    }
    if let setCallbackFn = symbol("PikaSetEventCallback", as: PikaSetEventCallbackFn.self) {
      setCallbackFn(pikaOnEvent)
    }
  }

  private func loadLibrary() {
    var candidates: [String] = []
    if let frameworks = Bundle.main.privateFrameworksPath {
      candidates.append(frameworks + "/libpikapika.dylib")
    }
    candidates.append(Bundle.main.bundlePath + "/Contents/Frameworks/libpikapika.dylib")
    candidates.append(Bundle.main.bundlePath + "/Contents/MacOS/libpikapika.dylib")
    for path in candidates {
      handle = dlopen(path, RTLD_NOW)
      if handle != nil {
        break
      }
    }
    guard handle != nil else {
      NSLog("pikapika core library not found: %@", String(cString: dlerror()))
      return
    }
    flatInvokeFn = symbol("PikaFlatInvoke", as: PikaFlatInvokeFn.self)
    lastErrorFn = symbol("PikaLastError", as: PikaLastErrorFn.self)
    freeStringFn = symbol("PikaFreeString", as: PikaFreeStringFn.self)
  }

  private func symbol<T>(_ name: String, as type: T.Type) -> T? {
    guard let handle = handle, let pointer = dlsym(handle, name) else {
      return nil
    }
    return unsafeBitCast(pointer, to: T.self)
  }

  func flatInvoke(method: String, params: String) -> String? {
    guard let fn = flatInvokeFn else {
      return nil
    }
    var response: UnsafeMutablePointer<CChar>?
    method.withCString { methodPointer in
      params.withCString { paramsPointer in
        response = fn(methodPointer, paramsPointer)
      }
    }
    guard let result = response else {
      return nil
    }
    let text = String(cString: result)
    freeStringFn?(result)
    return text
  }

  func lastError() -> String? {
    guard let fn = lastErrorFn, let error = fn() else {
      return nil
    }
    let text = String(cString: error)
    freeStringFn?(error)
    return text
  }
}

class MainFlutterWindow: NSWindow {
  private var methodChannel: FlutterMethodChannel?
  private var networkChannel: FlutterMethodChannel?
  private var eventChannel: FlutterEventChannel?

  override func awakeFromNib() {
    let flutterViewController = FlutterViewController.init()
    let windowFrame = self.frame
    self.contentViewController = flutterViewController
    self.setFrame(windowFrame, display: true)

    RegisterGeneratedPlugins(registry: flutterViewController)

    PikapikaCore.shared.start()
    registerChannels(binaryMessenger: flutterViewController.engine.binaryMessenger)

    super.awakeFromNib()
  }

  private func registerChannels(binaryMessenger: FlutterBinaryMessenger) {
    let methodChannel = FlutterMethodChannel(name: "method", binaryMessenger: binaryMessenger)
    methodChannel.setMethodCallHandler { [weak self] call, result in
      self?.handleMethodCall(call, result: result)
    }
    self.methodChannel = methodChannel

    let networkChannel = FlutterMethodChannel(name: "network", binaryMessenger: binaryMessenger)
    networkChannel.setMethodCallHandler { call, result in
      switch call.method {
      case "getNetworkType":
        result("wifi")
      case "getIsMobile":
        result(false)
      default:
        result(FlutterMethodNotImplemented)
      }
    }
    self.networkChannel = networkChannel

    let eventChannel = FlutterEventChannel(name: "flatEvent", binaryMessenger: binaryMessenger)
    eventChannel.setStreamHandler(PikaEventStreamHandler.shared)
    self.eventChannel = eventChannel
  }

  private func handleMethodCall(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
    switch call.method {
    case "flatInvoke":
      guard let args = call.arguments as? [String: Any],
            let method = args["method"] as? String,
            let params = args["params"] as? String else {
        result(FlutterError(code: "flatInvoke", message: "params error", details: nil))
        return
      }
      if let response = PikapikaCore.shared.flatInvoke(method: method, params: params) {
        result(response)
      } else {
        let message = PikapikaCore.shared.lastError() ?? "pikapika core library not loaded"
        result(FlutterError(code: "flatInvoke", message: message, details: nil))
      }
    case "dataLocal":
      result(PikapikaCore.shared.dataDir)
    case "migrate":
      result(nil)
    case "verifyAuthentication":
      result(true)
    case "fontList":
      result([String]())
    case "setFullScreen":
      let full = (call.arguments as? Bool) ?? false
      if full != self.styleMask.contains(.fullScreen) {
        self.toggleFullScreen(nil)
      }
      result(nil)
    case "closeWindow":
      self.close()
      result(nil)
    default:
      result(FlutterMethodNotImplemented)
    }
  }
}
