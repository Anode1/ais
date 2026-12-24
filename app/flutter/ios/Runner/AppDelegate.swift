import Flutter
import UIKit

@main
@objc class AppDelegate: FlutterAppDelegate, FlutterImplicitEngineDelegate {
  override func application(
    _ application: UIApplication,
    didFinishLaunchingWithOptions launchOptions: [UIApplication.LaunchOptionsKey: Any]?
  ) -> Bool {
    return super.application(application, didFinishLaunchingWithOptions: launchOptions)
  }

  func didInitializeImplicitFlutterEngine(_ engineBridge: FlutterImplicitEngineBridge) {
    GeneratedPluginRegistrant.register(with: engineBridge.pluginRegistry)
    registerBackupChannel(engineBridge)
    // Scan-to-join (SceneDelegate.swift): the channel lives on this messenger,
    // which exists here; the scene's window does not reliably carry the Flutter
    // controller when a link cold-starts the app.
    if let messenger = engineBridge.pluginRegistry
      .registrar(forPlugin: "AisDeepLink")?.messenger() {
      DeepLink.install(messenger: messenger)
    }
  }

  // Nothing goes to any cloud. On iOS the index lives under Documents/, which iOS
  // backs up to iCloud BY DEFAULT -- the same leak Android's allowBackup is, only
  // the other way round. NSURLIsExcludedFromBackupKey is the only supported way to
  // opt a directory out, and it is native-only, so Dart asks for it over this
  // channel right after it creates the index dir (the flag needs the item to exist).
  // Android never calls this; see AndroidManifest.xml for its half.
  private func registerBackupChannel(_ engineBridge: FlutterImplicitEngineBridge) {
    guard let messenger = engineBridge.pluginRegistry
      .registrar(forPlugin: "AisBackup")?.messenger() else { return }
    FlutterMethodChannel(name: "ais/backup", binaryMessenger: messenger)
      .setMethodCallHandler { call, result in
        guard call.method == "excludeFromBackup", let path = call.arguments as? String else {
          result(FlutterMethodNotImplemented)
          return
        }
        var url = URL(fileURLWithPath: path)
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        do {
          try url.setResourceValues(values)
          result(true)
        } catch {
          result(false)
        }
      }

    // Keep the screen on while hosting a sync: the host shows a QR and waits up
    // to five minutes for the other device to scan it, well past the usual auto-
    // lock, so the code being aimed at simply vanished. Scoped to the host
    // dialog by the Dart side, and cleared when it closes.
    FlutterMethodChannel(name: "ais/screen", binaryMessenger: messenger)
      .setMethodCallHandler { call, result in
        guard let on = call.arguments as? Bool else {
          result(FlutterMethodNotImplemented)
          return
        }
        switch call.method {
        case "keepAwake": UIApplication.shared.isIdleTimerDisabled = on
        case "private": SceneDelegate.isPrivate = on  // an unlocked note is open
        default:
          result(FlutterMethodNotImplemented)
          return
        }
        result(true)
      }
  }
}
