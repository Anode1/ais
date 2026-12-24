import Flutter
import UIKit

// Scan-to-join: iOS opens an ais://sync?host=..&token=.. link (whole index) or
// an ais://tag?host=..&token=..&tag=.. link (one tag), a QR the host device
// showed, and routes it to the scene; it reaches Dart over the same
// 'ais/deeplink' channel the Android side uses. No in-app QR scanner.
//
// Two arrival paths, and BOTH are needed. A link that arrives while the app runs
// comes through scene(_:openURLContexts:). A link that COLD-STARTS the app --
// which is the ordinary case, since the user is pointing a camera at a QR, not
// switching back to an app already open -- is delivered in the connection options
// instead, and is simply lost if only the first is implemented. Dart asks for it
// with getInitialLink (see _wireDeepLinks).
//
// The channel is NOT made here. The first device test (2026-10-08) opened the app
// from the camera and nothing happened: at scene-connect time the window's root
// view controller is not reliably the Flutter controller yet, so a channel built
// from it installs no handler, Dart's getInitialLink fails into its silent catch,
// and the scan does nothing. AppDelegate installs the handler from the engine
// bridge's messenger, which exists by then; this file only stores and forwards.
class SceneDelegate: FlutterSceneDelegate {
  // A password or an unlocked note is on screen ("ais/screen", private): cover the window before iOS
  // takes the app switcher's picture, which it does when sceneDidEnterBackground
  // returns. The cover Dart draws can come too late for that.
  static var isPrivate = false
  private var cover: UIView?

  override func sceneDidEnterBackground(_ scene: UIScene) {
    super.sceneDidEnterBackground(scene)
    guard SceneDelegate.isPrivate, cover == nil, let window = window else { return }
    let view = UIView(frame: window.bounds)
    view.backgroundColor = .systemBackground
    view.autoresizingMask = [.flexibleWidth, .flexibleHeight]
    window.addSubview(view)
    cover = view
  }

  override func sceneDidBecomeActive(_ scene: UIScene) {
    super.sceneDidBecomeActive(scene)
    guard let view = cover else { return }
    cover = nil
    // Until Flutter draws again its layer holds the last frame before leaving,
    // which can show the note. The timer is for a frame that never comes.
    (window?.rootViewController as? FlutterViewController)?
      .setFlutterViewDidRenderCallback { view.removeFromSuperview() }
    DispatchQueue.main.asyncAfter(deadline: .now() + 1) { view.removeFromSuperview() }
  }

  override func scene(
    _ scene: UIScene,
    willConnectTo session: UISceneSession,
    options connectionOptions: UIScene.ConnectionOptions
  ) {
    if let url = connectionOptions.urlContexts.first(where: { $0.url.scheme == "ais" })?.url {
      DeepLink.arrived(url)
    }
    super.scene(scene, willConnectTo: session, options: connectionOptions)
  }

  override func scene(
    _ scene: UIScene,
    openURLContexts URLContexts: Set<UIOpenURLContext>
  ) {
    super.scene(scene, openURLContexts: URLContexts)
    if let url = URLContexts.first(where: { $0.url.scheme == "ais" })?.url {
      DeepLink.arrived(url)
    }
  }
}

// One pending link and one channel, shared by the scene (which receives links)
// and the app delegate (which owns the engine's messenger). getInitialLink is
// answered exactly once, like MainActivity.kt: the link is consumed by the first
// ask so a later rebuild cannot replay a sync the user already did.
//
// A link is held until Dart has ASKED once, not merely until the channel exists.
// The channel is installed while the storyboard instantiates the Flutter view
// controller, which is before scene(_:willConnectTo:) delivers a cold-start
// link and well before the Dart isolate runs; a message invoked on the channel
// in that window is dropped by the engine, not queued. So "channel exists" is
// the wrong test for "Dart can hear": the first getInitialLink is the signal,
// and only links after it are pushed as onLink.
enum DeepLink {
  private static var pending: String?
  private static var channel: FlutterMethodChannel?
  private static var dartAsked = false

  static func install(messenger: FlutterBinaryMessenger) {
    let ch = FlutterMethodChannel(name: "ais/deeplink", binaryMessenger: messenger)
    ch.setMethodCallHandler { call, result in
      if call.method == "getInitialLink" {
        dartAsked = true
        result(pending)
        pending = nil
      } else {
        result(FlutterMethodNotImplemented)
      }
    }
    channel = ch
  }

  static func arrived(_ url: URL) {
    if dartAsked, let ch = channel {
      ch.invokeMethod("onLink", arguments: url.absoluteString)
    } else {
      pending = url.absoluteString
    }
  }
}
