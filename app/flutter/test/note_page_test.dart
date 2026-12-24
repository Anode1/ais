// A locked note on the Details page. Locked, it has no Copy. Unlocked, the text is read, copied and edited in place,
// and an edit is saved under the same password. A plain note edits the same way.
import 'dart:async';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:ais/ais_ffi.dart';
import 'package:ais/main.dart';

void main() {
  final copied = <String>[];
  // the engine's side: what each save was asked, and the code it answers
  final saves = <(int, String, String, String?)>[];
  var saveCode = 0;
  Completer<void>? opening; // holds the reply to Unlock back
  final private = <bool>[]; // the Android window flag, as asked for
  var now = DateTime(2026, 1, 1, 12);
  setUp(() {
    copied.clear();
    saves.clear();
    saveCode = 0;
    private.clear();
    opening = null;
    autoLockClock = () => now;
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(const MethodChannel('ais/screen'), (call) async {
      if (call.method == 'private') private.add(call.arguments as bool);
      if (call.method == 'copySecret') copied.add('secret:${call.arguments}');
      return true;
    });
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(SystemChannels.platform, (call) async {
      if (call.method == 'Clipboard.setData') {
        copied.add((call.arguments as Map)['text'] as String);
      }
      return null;
    });
  });

  // A search with one hit, its row on screen.
  Future<void> pumpHit(WidgetTester tester, String value, String shown) async {
    await tester.pumpWidget(MaterialApp(
        home: RecallPage(
      tagLookup: (_) => const [],
      tagCloud: () => const [],
      recallLookup: (_, __) => [Hit(1, value)],
      findLookup: (_) => const [],
      syncTag: (_, __, {url, port = 0}) async => throw 'no sync here',   // links are taken
      revealHook: (v, p) async {
        await opening?.future;
        return p == 'pw' && v == 'aisc:ciphertext' ? 'one\ntwo' : null;
      },
      saveTextHook: (id, old, text, pass) async {
        saves.add((id, old, text, pass));
        return (saveCode, saveCode == 0 ? (pass == null ? text : 'aisc:new') : null);
      },
    )));
    await tester.pump();
    await tester.enterText(find.byType(TextField).first, 'wifi');
    await tester.pump(const Duration(milliseconds: 300));
    await tester.pump();
    expect(find.text(shown), findsOneWidget);
  }

  Future<void> pumpLockedHit(WidgetTester tester) =>
      pumpHit(tester, 'aisc:ciphertext', 'locked');

  Future<void> settle(WidgetTester tester) async {
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 400));
  }

  Future<void> typePassword(WidgetTester tester, String pw) async {
    await tester.enterText(find.widgetWithText(TextField, 'Password'), pw);
    await tester.tap(find.widgetWithText(FilledButton, 'Unlock').last);
    await settle(tester);
    await settle(tester);
  }

  // Unlock from the Details page.
  Future<void> unlockPage(WidgetTester tester) async {
    await tester.tap(find.text('Unlock'));
    await settle(tester);
    await typePassword(tester, 'pw');
  }

  // Time passes with the page on screen; the page looks every 5 seconds.
  Future<void> idle(WidgetTester tester, Duration d) async {
    now = now.add(d);
    await tester.pump(const Duration(seconds: 5));
    await tester.pump();
  }

  void go(WidgetTester tester, List<AppLifecycleState> states) =>
      states.forEach(tester.binding.handleAppLifecycleStateChanged);
  const out = [
    AppLifecycleState.inactive,
    AppLifecycleState.hidden,
    AppLifecycleState.paused
  ];
  const back = [
    AppLifecycleState.hidden,
    AppLifecycleState.inactive,
    AppLifecycleState.resumed
  ];

  // Its text is not there to copy, share or edit; Unlock is in the page itself.
  testWidgets('a locked note offers Unlock and no Copy', (tester) async {
    await pumpLockedHit(tester);
    await tester.tap(find.byTooltip('More'));
    await settle(tester);
    expect(find.text('Edit tags'), findsOneWidget);
    expect(find.text('Copy'), findsNothing);
    await tester.tapAt(const Offset(5, 5)); // closes the menu
    await settle(tester);
    await tester.tap(find.text('locked'));
    await settle(tester);
    expect(find.text('Details'), findsOneWidget);
    for (final a in ['Copy', 'Share', 'Edit text']) {
      expect(find.byTooltip(a), findsNothing);
    }
    await unlockPage(tester);
    expect(find.text('one\ntwo'), findsOneWidget);
  });

  // Encrypted documents are opened by the command line only.
  testWidgets('a locked document says where it opens', (tester) async {
    await pumpHit(tester, 'aisc:@blobs/x.aisc', 'locked document');
    expect(find.byTooltip('Unlock'), findsNothing);
    await tester.tap(find.text('locked document'));
    await settle(tester);
    expect(find.text('locked document. Open it with ais in a terminal.'), findsOneWidget);
    expect(find.text('Unlock'), findsNothing);
  });

  // Unlock from the row, with the right password: the Details page shows the text.
  Future<void> unlockRow(WidgetTester tester, {String pw = 'pw'}) async {
    await pumpLockedHit(tester);
    await tester.tap(find.byTooltip('Unlock'));
    await settle(tester);
    await typePassword(tester, pw);
  }

  final editor = find.byWidgetPredicate((w) => w is TextField && w.maxLines == null);
  Future<void> press(WidgetTester tester, String label) async {
    await tester.tap(find.widgetWithText(TextButton, label));
    await settle(tester);
    await settle(tester);
  }

  testWidgets('Unlock shows the text on the Details page, and Copy copies it',
      (tester) async {
    await unlockRow(tester);
    expect(find.text('Details'), findsOneWidget);
    expect(find.text('one\ntwo'), findsOneWidget);
    // the same actions as an ordinary note
    for (final a in ['Edit text', 'Copy', 'Share', 'More']) {
      expect(find.byTooltip(a), findsOneWidget);
    }
    expect(find.byTooltip('Unlock'), findsNothing);
    await tester.tap(find.byTooltip('Copy'));
    await settle(tester);
    expect(copied, ['secret:one\ntwo']); // marked for Android's preview
  });

  testWidgets('Unlock can show the password being typed', (tester) async {
    await pumpLockedHit(tester);
    await tester.tap(find.byTooltip('Unlock'));
    await settle(tester);
    final field = find.widgetWithText(TextField, 'Password');
    await tester.enterText(field, 'typed');
    expect(tester.widget<TextField>(field).obscureText, isTrue);
    await tester.tap(find.byTooltip('Show password'));
    await settle(tester);
    expect(tester.widget<TextField>(field).obscureText, isFalse);
    final f = tester.widget<TextField>(field);
    expect(f.controller!.text, 'typed');
    // shown, it is an ordinary field to the keyboard
    expect(
        [f.autocorrect, f.enableSuggestions, f.enableIMEPersonalizedLearning],
        [false, false, false]);
    expect(f.smartDashesType, SmartDashesType.disabled);
    expect(f.smartQuotesType, SmartQuotesType.disabled);
    await tester.tap(find.byTooltip('Hide password'));
    await settle(tester);
    expect(tester.widget<TextField>(field).obscureText, isTrue);
  });

  testWidgets('a wrong password stays in its field, selected, for another try',
      (tester) async {
    await unlockRow(tester, pw: 'nope');
    expect(find.text('Details'), findsNothing);
    expect(find.text('Wrong password. Try again.'), findsOneWidget);
    final c = tester
        .widget<TextField>(find.widgetWithText(TextField, 'Password'))
        .controller!;
    expect((c.text, c.selection.start, c.selection.end), ('nope', 0, 4));
    await typePassword(tester, '');
    expect(find.text('Type the password first.'), findsOneWidget);
    await typePassword(tester, 'pw');
    expect(find.text('one\ntwo'), findsOneWidget);
  });

  testWidgets('the time limits close the password field, typed text and all',
      (tester) async {
    await pumpLockedHit(tester);
    for (final away in [false, true]) {
      await tester.tap(find.byTooltip('Unlock'));
      await settle(tester);
      expect(private.last, isTrue); // the typed password can be shown
      await tester.enterText(find.widgetWithText(TextField, 'Password'), 'pw');
      if (away) {
        go(tester, out);
        now = now.add(const Duration(minutes: 2));
        go(tester, back);
      } else {
        await idle(tester, const Duration(minutes: 5));
      }
      await settle(tester);
      await settle(tester);
      expect(find.widgetWithText(TextField, 'Password'), findsNothing);
      expect(find.text('locked'), findsOneWidget); // the list is still there
      expect(private.last, isFalse);
    }
  });

  testWidgets('an unlocked note edits in place under the same password',
      (tester) async {
    await unlockRow(tester);
    await tester.tap(find.byTooltip('Edit text'));
    await settle(tester);
    expect(tester.widget<TextField>(editor).controller!.text, 'one\ntwo');
    await tester.enterText(editor, 'one\n2');
    await press(tester, 'Save');
    expect(saves, [(1, 'aisc:ciphertext', 'one\n2', 'pw')]);
    expect(find.text('Details'), findsOneWidget);
    expect(find.text('one\n2'), findsOneWidget);
    // a second edit starts from the value the first one stored
    await tester.tap(find.byTooltip('Edit text'));
    await settle(tester);
    await tester.enterText(editor, 'three');
    await press(tester, 'Save');
    expect(saves.last, (1, 'aisc:new', 'three', 'pw'));
  });

  testWidgets('a refused save keeps the editor and its text', (tester) async {
    saveCode = -2;
    await unlockRow(tester);
    await tester.tap(find.byTooltip('Edit text'));
    await settle(tester);
    await tester.enterText(editor, 'changed');
    await press(tester, 'Save');
    expect(find.textContaining('An item already holds that text'), findsOneWidget);
    expect(tester.widget<TextField>(editor).controller!.text, 'changed');
  });

  testWidgets('Cancel and Back ask before they drop a change', (tester) async {
    await unlockRow(tester);
    await tester.tap(find.byTooltip('Edit text'));
    await settle(tester);
    await press(tester, 'Cancel'); // untouched: nothing to ask about
    expect(find.text('Discard your changes?'), findsNothing);
    expect(editor, findsNothing);
    await tester.tap(find.byTooltip('Edit text'));
    await settle(tester);
    await tester.enterText(editor, 'changed');
    for (final leave in [
      () => press(tester, 'Cancel'),
      () => tester.binding.handlePopRoute(),
    ]) {
      await leave();
      await settle(tester);
      expect(find.text('Discard your changes?'), findsOneWidget);
      await tester.tap(find.descendant(
          of: find.byType(AlertDialog), matching: find.text('Cancel')));
      await settle(tester);
      expect(tester.widget<TextField>(editor).controller!.text, 'changed');
    }
    await press(tester, 'Cancel');
    await tester.tap(find.widgetWithText(FilledButton, 'Discard'));
    await settle(tester);
    expect(editor, findsNothing);
    expect(find.text('one\ntwo'), findsOneWidget);
    expect(saves, isEmpty);
  });

  testWidgets('Edit text in a row menu opens the editor and returns to the list',
      (tester) async {
    await pumpHit(tester, 'plain note', 'plain note');
    await tester.tap(find.byTooltip('More'));
    await settle(tester);
    await tester.tap(find.text('Edit text'));
    await settle(tester);
    await tester.enterText(editor, 'plain note 2');
    await press(tester, 'Save');
    expect(saves, [(1, 'plain note', 'plain note 2', null)]);
    expect(editor, findsNothing);
    expect(find.text('Details'), findsNothing);
  });

  testWidgets('an open locked note locks after 5 minutes untouched',
      (tester) async {
    await unlockRow(tester);
    expect(private, [true]);
    await idle(tester, const Duration(minutes: 4, seconds: 50));
    expect(find.text('one\ntwo'), findsOneWidget);
    await tester.tapAt(const Offset(200, 500)); // a touch starts it again
    await idle(tester, const Duration(minutes: 4, seconds: 50));
    expect(find.text('one\ntwo'), findsOneWidget);
    await idle(tester, const Duration(seconds: 10));
    expect(find.text('one\ntwo'), findsNothing);
    expect(find.text('locked'), findsOneWidget);
    expect(private, [true, false]);
  });

  testWidgets('another app in front: open under 2 minutes, locked from there',
      (tester) async {
    await unlockRow(tester);
    go(tester, out);
    now = now.add(const Duration(seconds: 110));
    go(tester, back);
    await settle(tester);
    expect(find.text('one\ntwo'), findsOneWidget);
    go(tester, out);
    now = now.add(const Duration(minutes: 2));
    go(tester, back);
    await settle(tester);
    expect(find.text('one\ntwo'), findsNothing);
  });

  // On the way back a frame can come before the app is in front.
  testWidgets('after 2 minutes away no frame shows the text', (tester) async {
    await unlockRow(tester);
    go(tester, out);
    now = now.add(const Duration(minutes: 2));
    go(tester, [AppLifecycleState.hidden, AppLifecycleState.inactive]);
    await tester.pump();
    expect(find.text('one\ntwo'), findsNothing);
    go(tester, [AppLifecycleState.resumed]);
    await settle(tester);
    expect(find.text('locked'), findsOneWidget);
  });

  testWidgets('leaving the app while Unlock works leaves the note locked',
      (tester) async {
    opening = Completer<void>();
    await unlockRow(tester);
    go(tester, out);
    opening!.complete();
    await tester.pump(const Duration(milliseconds: 10));
    now = now.add(const Duration(minutes: 10));
    go(tester, back);
    await settle(tester);
    await settle(tester);
    expect(find.text('one\ntwo'), findsNothing);
    expect(private, [true, false]); // the password field's
  });

  // From the selection menu too, and a copy that fails says so.
  testWidgets('Android copies and cuts a selection marked as secret', (tester) async {
    await unlockRow(tester);
    await tester.tap(find.byTooltip('Edit text'));
    await settle(tester);
    Future<void> select(int from, int to, String action) async {
      final e = tester.state<EditableTextState>(find.descendant(
          of: editor, matching: find.byType(EditableText)));
      e.userUpdateTextEditingValue(
          e.textEditingValue.copyWith(
              selection: TextSelection(baseOffset: from, extentOffset: to)),
          SelectionChangedCause.toolbar);
      await tester.pump();
      e.showToolbar();
      await settle(tester);
      await tester.tap(find.text(action));
      await settle(tester);
    }

    await select(0, 3, 'Copy');
    expect(copied, ['secret:one']);
    await select(0, 4, 'Cut');
    expect(copied.last, 'secret:one\n');
    expect(tester.widget<TextField>(editor).controller!.text, 'two');
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(const MethodChannel('ais/screen'),
            (call) async => throw PlatformException(code: 'no'));
    tester.state<ScaffoldMessengerState>(find.byType(ScaffoldMessenger).first)
        .clearSnackBars(); // the "Copied" before it
    await settle(tester);
    await select(0, 3, 'Cut');
    await settle(tester);
    expect(find.text("Couldn't copy"), findsOneWidget);
    expect(tester.widget<TextField>(editor).controller!.text, 'two');
  });

  // A share arriving, as the native side sends it.
  Future<void> share(WidgetTester tester) async {
    tester.binding.defaultBinaryMessenger.handlePlatformMessage(
        'ais/share',
        const StandardMethodCodec()
            .encodeMethodCall(const MethodCall('onShared', 'shared words')),
        (_) {});
    await settle(tester);
    await settle(tester);
  }

  final add = find.widgetWithText(TextField, 'What to remember');

  testWidgets('a share over a new item being typed asks first', (tester) async {
    await pumpHit(tester, 'plain note', 'plain note');
    await share(tester); // the sheet, nothing typed in it yet
    await share(tester);
    expect(find.text('Discard your changes?'), findsNothing);
    await tester.enterText(add, 'draft');
    await share(tester);
    expect(find.text('Discard your changes?'), findsOneWidget);
    await tester.tap(find.descendant(
        of: find.byType(AlertDialog), matching: find.text('Cancel')));
    await settle(tester);
    expect(tester.widget<TextField>(add).controller!.text, 'draft');
    await share(tester);
    await tester.tap(find.widgetWithText(FilledButton, 'Discard'));
    await settle(tester);
    await settle(tester);
    expect(tester.widget<TextField>(add).controller!.text, 'shared words');
  });

  testWidgets('a new item locked with a password is kept off the app switcher',
      (tester) async {
    await pumpHit(tester, 'plain note', 'plain note');
    await share(tester);
    expect(private, isEmpty);
    await tester.tap(find.text('Lock with a password'));
    await settle(tester);
    expect(private, [true]);
    for (final l in ['Password', 'Repeat password']) {
      final f = tester.widget<TextField>(find.widgetWithText(TextField, l));
      expect([f.autocorrect, f.enableSuggestions], [false, false]);
      expect(f.smartDashesType, SmartDashesType.disabled);
    }
    await tester.ensureVisible(find.text('Lock with a password'));
    await tester.tap(find.text('Lock with a password'));
    await settle(tester);
    expect(private, [true, false]);
    await tester.tap(find.text('Lock with a password'));
    await settle(tester);
    await tester.tap(find.widgetWithText(TextButton, 'Cancel'));
    await settle(tester);
    await settle(tester);
    expect(private, [true, false, true, false]);
  });

  // A scanned link or a share closes every page: unsaved changes are asked about.
  for (final (channel, method, arg) in [
    ('ais/share', 'onShared', 'shared words'),
    ('ais/deeplink', 'onLink', 'ais://sync?host=192.168.1.5:47000&token=abc'),
  ]) {
    testWidgets('$channel over unsaved changes asks first', (tester) async {
      await unlockRow(tester);
      await tester.tap(find.byTooltip('Edit text'));
      await settle(tester);
      await tester.enterText(editor, 'draft');
      Future<void> arrive() async {
        tester.binding.defaultBinaryMessenger.handlePlatformMessage(channel,
            const StandardMethodCodec().encodeMethodCall(MethodCall(method, arg)), (_) {});
        await settle(tester);
        await settle(tester);
      }

      await arrive();
      expect(find.text('Discard your changes?'), findsOneWidget);
      await tester.tap(find.descendant(
          of: find.byType(AlertDialog), matching: find.text('Cancel')));
      await settle(tester);
      expect(tester.widget<TextField>(editor).controller!.text, 'draft');
      await arrive();
      await tester.tap(find.widgetWithText(FilledButton, 'Discard'));
      await settle(tester);
      await settle(tester);
      expect(find.text('draft'), findsNothing);
      expect(find.text('Edit text'), findsNothing);
    });
  }

  testWidgets('a time limit keeps unsaved changes for Unlock, without the password',
      (tester) async {
    await unlockRow(tester);
    await tester.tap(find.byTooltip('Edit text'));
    await settle(tester);
    final f = tester.widget<TextField>(editor);
    expect(
        [f.autocorrect, f.enableSuggestions, f.enableIMEPersonalizedLearning],
        [false, false, false]);
    expect(f.autofillHints, isNull); // null keeps it from the autofill service
    expect(f.smartDashesType, SmartDashesType.disabled);
    expect(f.smartQuotesType, SmartQuotesType.disabled);
    await tester.enterText(editor, 'draft');
    await idle(tester, const Duration(minutes: 5));
    expect(editor, findsNothing);
    expect(find.text('draft'), findsNothing);
    expect(find.text('locked, unsaved changes kept'), findsOneWidget);
    // Back asks, and Cancel stays
    await tester.binding.handlePopRoute();
    await settle(tester);
    expect(find.text('Discard your changes?'), findsOneWidget);
    await tester.tap(find.descendant(
        of: find.byType(AlertDialog), matching: find.text('Cancel')));
    await settle(tester);
    await unlockPage(tester);
    expect(tester.widget<TextField>(editor).controller!.text, 'draft');
    await press(tester, 'Save');
    expect(saves, [(1, 'aisc:ciphertext', 'draft', 'pw')]);
    expect(find.text('draft'), findsOneWidget);
  });

  testWidgets('Discard on a kept draft leaves the page', (tester) async {
    await unlockRow(tester);
    await tester.tap(find.byTooltip('Edit text'));
    await settle(tester);
    await tester.enterText(editor, 'draft');
    await idle(tester, const Duration(minutes: 5));
    await tester.binding.handlePopRoute();
    await settle(tester);
    await tester.tap(find.widgetWithText(FilledButton, 'Discard'));
    await settle(tester);
    await settle(tester);
    expect(find.text('Details'), findsNothing);
    expect(saves, isEmpty);
  });

  testWidgets('an untouched editor locks as a read note does', (tester) async {
    await unlockRow(tester);
    await tester.tap(find.byTooltip('Edit text'));
    await settle(tester);
    await idle(tester, const Duration(minutes: 5));
    expect(find.text('locked'), findsOneWidget);
    await tester.binding.handlePopRoute(); // nothing to ask about
    await settle(tester);
    await settle(tester);
    expect(find.text('Details'), findsNothing);
  });

  testWidgets('leaving the page ends the private window', (tester) async {
    await unlockRow(tester);
    await tester.binding.handlePopRoute();
    await settle(tester);
    await settle(tester);
    expect(private, [true, false]);
  });

  testWidgets('iOS covers the note while the app is not in front',
      (tester) async {
    await unlockRow(tester);
    final cover = find.byWidgetPredicate(
        (w) => w is Stack && w.fit == StackFit.expand && w.children.length == 2);
    expect(cover, findsNothing);
    go(tester, [AppLifecycleState.inactive]);
    await tester.pump();
    expect(cover, findsOneWidget);
    go(tester, [AppLifecycleState.resumed]);
    await tester.pump();
    expect(cover, findsNothing);
  }, variant: TargetPlatformVariant.only(TargetPlatform.iOS));

  testWidgets('an ordinary note has no time limit', (tester) async {
    await pumpHit(tester, 'plain note', 'plain note');
    await tester.tap(find.byTooltip('More'));
    await settle(tester);
    await tester.tap(find.text('Edit text'));
    await settle(tester);
    await tester.enterText(editor, 'plain draft');
    await idle(tester, const Duration(hours: 1));
    expect(tester.widget<TextField>(editor).controller!.text, 'plain draft');
    expect(private, isEmpty);
  });
}
