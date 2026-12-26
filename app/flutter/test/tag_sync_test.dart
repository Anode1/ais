// Sync one tag (tag_sync.dart, PRIVATE/tag-sync-ui.md): the pane, the two
// confirms, the link parser and the result sentence, all engine-less. Bounded
// pump()s where the page is under test, never pumpAndSettle there.
import 'dart:async';

import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:qr_flutter/qr_flutter.dart';
import 'package:ais/ais_ffi.dart';
import 'package:ais/main.dart';
import 'package:ais/tag_sync.dart';

// The page with every sync seam set: no engine, a link reaches it over the
// deep-link channel. [sync] records each call.
Future<void> pumpPage(WidgetTester tester,
    {required Future<TagSyncResult> Function(String tag, String token,
            {String? url, int port})
        sync,
    bool Function(String url)? far}) async {
  await tester.pumpWidget(MaterialApp(
      home: RecallPage(
    tagLookup: (_) => const [],
    tagCloud: () => const [],
    recallLookup: (_, __) => const [],
    findLookup: (_) => const [],
    timelineLookup: (_) => const [],
    tagCount: (t) => tagSyncable(t) ? (2, 0) : null,
    syncTag: sync,
    urlIsFar: far ?? (_) => false,
  )));
  await tester.pump();
  await tester.pump(const Duration(milliseconds: 50));
}

// A link as the OS hands it over: not awaited, its handler waits on dialogs.
Future<void> sendLink(WidgetTester tester, String link) async {
  tester.binding.defaultBinaryMessenger.handlePlatformMessage('ais/deeplink',
      const StandardMethodCodec().encodeMethodCall(MethodCall('onLink', link)), (_) {});
  await settle(tester);
}

Future<void> settle(WidgetTester tester) async {
  for (var i = 0; i < 4; i++) {
    await tester.pump(const Duration(milliseconds: 300));
  }
}

const kTripLink = 'ais://tag?host=192.168.1.5%3A8766&token=ab12&tag=trip';

// A button that runs [open] and keeps what it returned.
Future<void> host(WidgetTester tester, Future<Object?> Function(BuildContext) open,
    void Function(Object?) got) async {
  await tester.pumpWidget(MaterialApp(
      home: Scaffold(
          body: Builder(
              builder: (ctx) => TextButton(
                  onPressed: () async => got(await open(ctx)),
                  child: const Text('open'))))));
  await tester.tap(find.text('open'));
  await tester.pumpAndSettle();
}

void main() {
  group('the pane', () {
    // A refused tag shows the message and neither button leaves the pane.
    testWidgets('a refused tag stays with the message', (tester) async {
      Object? got = 'unset';
      await host(
          tester,
          (ctx) => askTagSync(ctx,
              lookup: (_) => const [], accepts: (t) => t != 'refused'),
          (v) => got = v);
      expect(find.text('Sync one tag'), findsOneWidget);
      expect(
          find.text(
              'The same tag on both devices. Use a new one to hand over a few items.'),
          findsOneWidget);
      for (final t in ['due:2028', 'two words', 'a,b', 'a|b', '-x', 'refused']) {
        await tester.enterText(find.widgetWithText(TextField, 'Tag'), t);
        await tester.pump();
        for (final b in ['Show a code', 'Type the code']) {
          await tester.tap(find.text(b));
          await tester.pumpAndSettle();
          expect(find.text(kTagRefused), findsOneWidget, reason: '"$t" via $b');
          expect(got, 'unset', reason: '"$t" via $b');
        }
      }
      // An empty field: the buttons do nothing and no message shows.
      await tester.enterText(find.widgetWithText(TextField, 'Tag'), '');
      await tester.pump();
      for (final b in ['Show a code', 'Type the code']) {
        await tester.tap(find.text(b));
        await tester.pumpAndSettle();
        expect(find.text(kTagRefused), findsNothing, reason: 'empty via $b');
        expect(find.text('Sync one tag'), findsOneWidget);
        expect(got, 'unset');
      }
    });

    // The tag field takes a tag as typed: no autocorrect, no suggestions.
    testWidgets('the tag field does not autocorrect', (tester) async {
      await host(tester, (ctx) => askTagSync(ctx, lookup: (_) => const []), (_) {});
      final f = tester.widget<TextField>(find.widgetWithText(TextField, 'Tag'));
      expect(f.autocorrect, isFalse);
      expect(f.enableSuggestions, isFalse);
    });

    // A good tag leaves with the button's mode and the trimmed tag.
    testWidgets('a good tag proceeds', (tester) async {
      Object? got;
      await host(tester, (ctx) => askTagSync(ctx, lookup: (_) => const []),
          (v) => got = v);
      await tester.enterText(find.widgetWithText(TextField, 'Tag'), 'trip ');
      await tester.tap(find.text('Show a code'));
      await tester.pumpAndSettle();
      expect(got, ('host', 'trip'));
      await tester.tap(find.text('open'));
      await tester.pumpAndSettle();
      await tester.enterText(find.widgetWithText(TextField, 'Tag'), 'trip');
      await tester.tap(find.text('Type the code'));
      await tester.pumpAndSettle();
      expect(got, ('join', 'trip'));
    });

    // The field opens filled when the caller names a tag.
    testWidgets('a given tag fills the field', (tester) async {
      await host(
          tester,
          (ctx) => askTagSync(ctx, initial: 'home', lookup: (_) => const []),
          (_) {});
      expect(tester.widget<TextField>(find.widgetWithText(TextField, 'Tag'))
          .controller!.text, 'home');
    });
  });

  // The host confirm, by count, with the locked line for one and many.
  test('the host confirm texts', () {
    expect(tagHostBody('trip', 3, 0),
        '3 items tagged trip go to the other device, and its items tagged trip '
        'come here. They arrive tagged trip only; other tags stay where they '
        'are. Nothing is deleted on either device. This is one round: an item '
        'crossed off here later is not removed there.');
    expect(tagHostBody('trip', 1, 0), startsWith('1 item tagged trip goes to the other device,'));
    expect(tagHostBody('trip', 0, 0),
        'You have no items tagged trip, so nothing goes from here. The other '
        "device's items tagged trip come here, tagged trip only. Nothing is "
        'deleted on either device.');
    expect(tagHostBody('trip', 2, 1), endsWith('\n\n1 locked item stays here.'));
    expect(tagHostBody('trip', 2, 4), endsWith('\n\n4 locked items stay here.'));
    expect(tagHostBody('pass', 2, 1, stay: ['password', 'pwd']),
        endsWith('\n\nThe items tagged password, pwd stay here.\n\n1 locked item stays here.'));
  });

  testWidgets('the host confirm dialog: Sync TAG?, Cancel, Show a code',
      (tester) async {
    Object? got;
    await host(tester, (ctx) => askTagHost(ctx, 'trip', 2, 1, stay: ['tour']), (v) => got = v);
    expect(find.text('Sync trip?'), findsOneWidget);
    expect(find.text(tagHostBody('trip', 2, 1, stay: ['tour'])), findsOneWidget);
    await tester.tap(find.text('Cancel'));
    await tester.pumpAndSettle();
    expect(got, false);
    await tester.tap(find.text('open'));
    await tester.pumpAndSettle();
    await tester.tap(find.text('Show a code'));
    await tester.pumpAndSettle();
    expect(got, true);
  });

  // The joiner confirm names the tag, the address and the count; its first
  // sentence says who named the tag.
  test('the joiner confirm texts', () {
    expect(tagJoinBody('trip', '192.168.1.5:8766', 3, 0),
        'The other device (192.168.1.5:8766) offers the tag trip. Its items tagged '
        'trip come here, and your 3 items tagged trip go there. They arrive '
        'tagged trip only; other tags stay where they are. Nothing is deleted '
        'on either device.');
    expect(tagJoinBody('trip', 'h:1', 1, 0),
        contains('and your 1 item tagged trip goes there.'));
    expect(tagJoinBody('trip', 'h:1', 0, 0),
        'The other device (h:1) offers the tag trip. Its items tagged trip come '
        'here, tagged trip only. You have no items tagged trip, so nothing goes '
        'from here. Nothing is deleted on either device.');
    expect(tagJoinBody('trip', 'h:1', 0, 0, typed: true),
        startsWith('You typed the tag trip; the other device (h:1) must show '
            'the same tag. Its items tagged trip come here, tagged trip only.'));
    expect(tagJoinBody('trip', 'h:1', 2, 2), endsWith('\n\n2 locked items stay here.'));
  });

  // Cancel returns without syncing; Sync TAG proceeds. Cancel is the
  // emphasised default, on the left.
  testWidgets('the joiner confirm dialog', (tester) async {
    Object? got;
    await host(tester,
        (ctx) => askTagJoin(ctx, 'trip', '192.168.1.5:8766', 3, 0), (v) => got = v);
    expect(find.text('Sync one tag?'), findsOneWidget);
    final cancel = find.widgetWithText(FilledButton, 'Cancel');
    expect(tester.widget<FilledButton>(cancel).autofocus, isTrue);
    expect(tester.getCenter(cancel).dx,
        lessThan(tester.getCenter(find.widgetWithText(TextButton, 'Sync trip')).dx));
    expect(find.textContaining('192.168.1.5:8766'), findsOneWidget);
    expect(find.textContaining('your 3 items tagged trip'), findsOneWidget);
    await tester.tap(find.text('Cancel'));
    await tester.pumpAndSettle();
    expect(got, false);
    await tester.tap(find.text('open'));
    await tester.pumpAndSettle();
    await tester.tap(find.text('Sync trip'));
    await tester.pumpAndSettle();
    expect(got, true);
  });

  group('links', () {
    // A percent-encoded tag comes back decoded, and tagLink round-trips.
    test('a tag link is decoded', () {
      final l = parseTagLink(
          'ais://tag?host=192.168.1.5%3A8766&token=ab12&tag=caf%C3%A9%3Ax');
      expect(l, (host: '192.168.1.5:8766', token: 'ab12', tag: 'café:x'));
      expect(parseTagLink(tagLink('10.0.0.2:8767', 'cd', 'été/2027')),
          (host: '10.0.0.2:8767', token: 'cd', tag: 'été/2027'));
    });

    // A tag no sync takes, a missing part, a broken escape: refused.
    test('a bad tag link is refused', () {
      for (final link in [
        'ais://tag?host=h:1&token=t&tag=due:2028',
        'ais://tag?host=h:1&token=t&tag=DUE%3A2028',
        'ais://tag?host=h:1&token=t&tag=two%20words',
        'ais://tag?host=h:1&token=t&tag=two+words',
        'ais://tag?host=h:1&token=t&tag=a,b',
        'ais://tag?host=h:1&token=t&tag=-x',
        'ais://tag?host=h:1&token=t',
        'ais://tag?host=h:1&tag=x',
        'ais://tag?token=t&tag=x',
        'ais://tag?host=h:1&token=t&tag=%E0%A4',
      ]) {
        expect(parseTagLink(link), isNull, reason: link);
      }
    });

    // The whole-index link is not a tag link: _handleLink keeps routing it
    // to the whole-index join.
    test('a sync link is not a tag link', () {
      expect(parseTagLink('ais://sync?host=h:1&token=t'), isNull);
      expect(parseTagLink('ais://sync?host=h:1&token=t&tag=x'), isNull);
    });
  });

  // The result: arrived counts the new items only; those already here that
  // gained the tag are named only when there are some.
  test('the result sentence', () {
    expect(tagSyncDone('trip', const TagSyncResult(0, 3, 2, 1)),
        'Synced trip. 2 arrived, 1 of yours gained the tag, 3 sent. Nothing was deleted.');
    expect(tagSyncDone('trip', const TagSyncResult(0, 1, 1, 0)),
        'Synced trip. 1 arrived, 1 sent. Nothing was deleted.');
    expect(tagSyncDone('trip', const TagSyncResult(0, 0, 0, 0)),
        'Synced trip. 0 arrived, 0 sent. Nothing was deleted.');
    expect(TagSyncResult.parse('0 4 2 1').sent, 4);
    expect(TagSyncResult.parse('-3 0 0 0').code, -3);
  });

  // Malformed engine text: a result reads as no peer, a count as refused.
  test('the parsers take malformed text', () {
    for (final t in ['', '0 1', 'x y z w', null]) {
      final r = TagSyncResult.parse(t);
      expect((r.code, r.sent, r.arrived, r.tagged), (-2, 0, 0, 0), reason: '$t');
    }
    expect(parseTagCount(''), isNull);
    expect(parseTagCount('x y z w'), isNull);
    expect(parseTagCount(null), isNull);
    expect(parseTagCount('0 1'), (0, 1));
    expect(parseTagCount('12 3\n'), (12, 3));
  });

  // What each side says for each code.
  test('the report sentences, host and joiner', () {
    const ok = TagSyncResult(0, 2, 1, 0);
    String h(int c) => tagSyncReportText('trip', c == 0 ? ok : TagSyncResult(c, 0, 0, 0), join: false);
    String j(int c) => tagSyncReportText('trip', c == 0 ? ok : TagSyncResult(c, 0, 0, 0), join: true);
    expect(h(0), 'Synced trip. 1 arrived, 2 sent. Nothing was deleted.');
    expect(h(1), 'Half done. Nothing was lost. Sync again to finish.');
    expect(h(2), 'Almost done. Sync once more to finish.');
    expect(h(-2), 'No device joined. The other device needs the same tag and the code shown here.');
    expect(h(-3), "Couldn't start a sync. Try again in a moment.");
    expect(j(0), h(0));
    expect(j(-1), 'That address looks wrong. Use http://host:port.');
    expect(j(-2), "Couldn't connect. Check the address, the code and the tag: "
        'all three are shown on the other device.');
  });

  // The engine's rule, ais_scope_key_ok, at its edges: NBSP and other Unicode
  // spaces pass, 255 bytes passes and 256 does not.
  test('the tag rule agrees with the engine', () {
    for (final t in [
      'a' * 255,
      '${'é' * 127}a', // 255 bytes
      'a\u00A0b',
      'a\u2003b',
      '\u00A0',
      'x-y',
      'dues:x',
      'xdue:1',
      'DUÉ:x',
      '.x',
      'a/b',
    ]) {
      expect(tagSyncable(t), isTrue, reason: t);
    }
    for (final t in [
      '',
      'a' * 256,
      'é' * 128, // 256 bytes
      'a b',
      'a\tb',
      'a\rb',
      'a\nb',
      'a,b',
      'a|b',
      '-x',
      'due:x',
      'DUE:2028',
      'Due:',
    ]) {
      expect(tagSyncable(t), isFalse, reason: t);
    }
  });

  // A desktop peer pastes the command: the tag is one shell word, as the
  // engine prints it.
  test('the desktop command quotes the tag', () {
    expect(shellWord("it's&b"), "'it'\\''s&b'");
    expect(shellWord('trip'), 'trip');
    expect(shellWord('café:x/y@1+2=3%_.-'), 'café:x/y@1+2=3%_.-');
    expect(shellWord('*'), "'*'");
    expect(tagHostDetail('10.0.0.2:8766', 'ab12', "it's&b"),
        'http://10.0.0.2:8766\ncode: ab12\ntag: it\'s&b\n\n'
        "desktop:  ais --sync http://10.0.0.2:8766 --token ab12 --just 'it'\\''s&b'");
  });

  // The nearby-device rows and their order.
  testWidgets('the Sync & backup rows', (tester) async {
    final picked = <String>[];
    await tester.pumpWidget(MaterialApp(
        home: Scaffold(body: Column(children: nearbySyncRows(picked.add)))));
    final titles = tester
        .widgetList<ListTile>(find.byType(ListTile))
        .map((t) => (t.title as Text).data)
        .toList();
    expect(titles, ['Show a code', 'Scan or type a code', 'Sync one tag',
        'Get AIS on the other device']);
    expect(find.text('Only the items under one tag, with another device'),
        findsOneWidget);
    for (final t in titles) {
      await tester.tap(find.text(t!));
    }
    expect(picked, ['host', 'join', 'tag', 'get']);
  });

  // The Tags row menu: Sync this tag under Make it the project, and it opens
  // the pane with that tag.
  testWidgets('Sync this tag opens the pane filled in', (tester) async {
    await tester.pumpWidget(MaterialApp(
        home: RecallPage(
      tagLookup: (_) => const [],
      tagCloud: () => const [TagRow('home', 3), TagRow('trip', 1)],
      recallLookup: (_, __) => const [],
      findLookup: (_) => const [],
      timelineLookup: (_) => const [],
      tagCount: (t) => tagSyncable(t) ? (1, 0) : null,
    )));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 50));
    await tester.tap(find.descendant(
        of: find.byType(NavigationBar), matching: find.text('Tags')));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 400));
    await tester.tap(find.descendant(
        of: find.widgetWithText(ListTile, 'trip'), matching: find.byIcon(Icons.more_vert)));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 400));
    final items = tester
        .widgetList<PopupMenuItem<String>>(find.byType(PopupMenuItem<String>))
        .map((i) => i.value)
        .toList();
    expect(items, ['project', 'tag-sync', 'synonyms', 'rename', 'untag']);
    await tester.tap(find.text('Sync this tag'));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 400));
    expect(find.text('Sync one tag'), findsOneWidget);
    expect(tester.widget<TextField>(find.widgetWithText(TextField, 'Tag'))
        .controller!.text, 'trip');
  });

  // The typed code dialog of a tag sync names the tag.
  testWidgets('the code dialog for a tag', (tester) async {
    await host(tester, (ctx) => askJoinCode(ctx, tag: 'trip'), (_) {});
    expect(find.text('Type the code for trip'), findsOneWidget);
    expect(find.text('Scan or type a code'), findsNothing);
  });

  // The off-network question names the tag; Cancel is the emphasised default,
  // on the left, as in Sync one tag?.
  testWidgets('Not on your network, with a tag', (tester) async {
    Object? got;
    await host(tester, (ctx) => askFarAddress(ctx, 'http://203.0.113.5:8766', tag: 'trip'),
        (v) => got = v);
    expect(find.text('Not on your network'), findsOneWidget);
    expect(
        find.text('http://203.0.113.5:8766 is not an address on a home or office '
            'network. Syncing sends your items tagged trip to that computer.'),
        findsOneWidget);
    final cancel = find.widgetWithText(FilledButton, 'Cancel');
    expect(tester.widget<FilledButton>(cancel).autofocus, isTrue);
    expect(tester.getCenter(cancel).dx,
        lessThan(tester.getCenter(find.widgetWithText(TextButton, 'Sync anyway')).dx));
    await tester.tap(cancel);
    await tester.pumpAndSettle();
    expect(got, false);
    await tester.tap(find.text('open'));
    await tester.pumpAndSettle();
    await tester.tap(find.text('Sync anyway'));
    await tester.pumpAndSettle();
    expect(got, true);
  });

  // The join dialog's Address and Code take text as typed; Address gets the
  // URL keyboard.
  testWidgets('the code dialog does not autocorrect', (tester) async {
    await host(tester, (ctx) => askJoinCode(ctx, tag: 'trip'), (_) {});
    final a = tester.widget<TextField>(find.widgetWithText(TextField, 'Address'));
    final c = tester.widget<TextField>(find.widgetWithText(TextField, 'Code'));
    expect([a.autocorrect, a.enableSuggestions, c.autocorrect, c.enableSuggestions],
        [false, false, false, false]);
    expect(a.keyboardType, TextInputType.url);
    expect(
        find.text('On the other device, choose Sync one tag, type trip and Show a '
            'code. Type its address and code here.'),
        findsOneWidget);
  });

  // A 320x568 phone with the keyboard up: every tag sync dialog scrolls
  // instead of overflowing (an overflow fails the test).
  testWidgets('the dialogs fit a small phone with the keyboard up', (tester) async {
    tester.view.physicalSize = const Size(320, 568);
    tester.view.devicePixelRatio = 1.0;
    tester.view.viewInsets = const FakeViewPadding(bottom: 260);
    addTearDown(tester.view.reset);
    const long = 'a-rather-long-tag-name-for-the-family-trip-2027';
    final opens = <Future<Object?> Function(BuildContext)>[
      (ctx) => askTagSync(ctx, lookup: (_) => const []),
      (ctx) => askTagHost(ctx, long, 12, 3),
      (ctx) => askTagJoin(ctx, long, '192.168.100.200:8766', 12, 3, typed: true),
      (ctx) => askJoinCode(ctx, tag: long),
    ];
    for (final open in opens) {
      await host(tester, open, (_) {});
      // The pane shows its refusal, the longest it gets.
      if (find.widgetWithText(TextField, 'Tag').evaluate().isNotEmpty) {
        await tester.enterText(find.widgetWithText(TextField, 'Tag'), 'a b');
        await tester.pump();
        expect(find.text(kTagRefused), findsOneWidget);
      }
      expect(tester.takeException(), isNull);
      await tester.pumpWidget(const SizedBox());
    }
  });

  group('the page', () {
    // A scanned tag link: the confirm, then the sync through the seam, then
    // the sentence. The device is not marked synced or backed up; the
    // keep-a-copy refresh is due only when something arrived.
    testWidgets('a scanned tag link syncs, and marks nothing synced', (tester) async {
      for (final (r, dirty) in [
        (const TagSyncResult(0, 1, 2, 1), true),
        (const TagSyncResult(0, 3, 0, 0), false),
      ]) {
        final calls = <(String, String, String?)>[];
        await pumpPage(tester, sync: (tag, token, {url, port = 0}) async {
          calls.add((tag, token, url));
          return r;
        });
        await sendLink(tester, kTripLink);
        expect(find.text('Sync one tag?'), findsOneWidget);
        expect(find.textContaining('The other device (192.168.1.5:8766) offers the tag trip.'),
            findsOneWidget);
        await tester.tap(find.text('Sync trip'));
        await settle(tester);
        expect(calls, [('trip', 'ab12', 'http://192.168.1.5:8766')]);
        expect(find.text(tagSyncDone('trip', r)), findsOneWidget);
        final st = tester.state(find.byType(RecallPage)) as dynamic;
        expect(st.syncMarksForTest, (dirty, null));
        await tester.pumpWidget(const SizedBox());
      }
    });

    // A failed join says the joiner's sentence and marks nothing.
    testWidgets('a failed tag join says so', (tester) async {
      await pumpPage(tester, sync: (tag, token, {url, port = 0}) async =>
          const TagSyncResult(-2, 0, 0, 0));
      await sendLink(tester, kTripLink);
      await tester.tap(find.text('Sync trip'));
      await settle(tester);
      expect(find.text(kTagJoinFailed), findsOneWidget);
      final st = tester.state(find.byType(RecallPage)) as dynamic;
      expect(st.syncMarksForTest, (false, null));
    });

    // An isolate that throws reads as no peer, and the next sync is not
    // blocked by it.
    testWidgets('a sync that throws frees the next one', (tester) async {
      var n = 0;
      await pumpPage(tester, sync: (tag, token, {url, port = 0}) async {
        if (n++ == 0) throw StateError('isolate died');
        return const TagSyncResult(0, 0, 1, 0);
      });
      await sendLink(tester, kTripLink);
      await tester.tap(find.text('Sync trip'));
      await settle(tester);
      expect(find.text(kTagJoinFailed), findsOneWidget);
      await tester.pump(const Duration(seconds: 5)); // the snackbar leaves
      await settle(tester);
      await sendLink(tester, kTripLink);
      await tester.tap(find.text('Sync trip'));
      await settle(tester);
      expect(n, 2);
      expect(find.text('Synced trip. 1 arrived, 0 sent. Nothing was deleted.'),
          findsOneWidget);
    });

    // Off the network: that question comes first, then the tag confirm; Cancel
    // on the first asks nothing more and syncs nothing.
    testWidgets('a far tag link asks Not on your network first', (tester) async {
      var calls = 0;
      await pumpPage(tester, far: (_) => true, sync: (tag, token, {url, port = 0}) async {
        calls++;
        return const TagSyncResult(0, 0, 0, 0);
      });
      await sendLink(tester, kTripLink);
      expect(find.text('Not on your network'), findsOneWidget);
      expect(find.text('Sync one tag?'), findsNothing);
      await tester.tap(find.text('Cancel'));
      await settle(tester);
      expect(find.text('Sync one tag?'), findsNothing);
      expect(calls, 0);
      await sendLink(tester, kTripLink);
      await tester.tap(find.text('Sync anyway'));
      await settle(tester);
      expect(find.text('Sync one tag?'), findsOneWidget);
      await tester.tap(find.text('Sync trip'));
      await settle(tester);
      expect(calls, 1);
    });

    // A tag no sync takes, in a link: the bad-link message, no confirm.
    testWidgets('a refused tag in a link is a bad link', (tester) async {
      await pumpPage(tester, sync: (tag, token, {url, port = 0}) async =>
          const TagSyncResult(0, 0, 0, 0));
      await sendLink(tester, 'ais://tag?host=h:1&token=t&tag=due%3A2028');
      expect(find.textContaining('That pairing link is incomplete.'), findsOneWidget);
      expect(find.text('Sync one tag?'), findsNothing);
    });

    // A link while a sync runs: refused with the busy sentence, the running
    // sync untouched.
    testWidgets('a link during a sync is refused', (tester) async {
      final running = Completer<TagSyncResult>();
      var calls = 0;
      await pumpPage(tester, sync: (tag, token, {url, port = 0}) {
        calls++;
        return running.future;
      });
      await sendLink(tester, kTripLink);
      await tester.tap(find.text('Sync trip'));
      await settle(tester);
      expect(find.text('Syncing...'), findsOneWidget);
      await sendLink(tester, kTripLink);
      expect(find.text('A sync is already running. Finish it first.'), findsOneWidget);
      expect(find.text('Sync one tag?'), findsNothing);
      expect(calls, 1);
      running.complete(const TagSyncResult(0, 0, 0, 0));
      await settle(tester);
      expect(find.text('Syncing...'), findsNothing);
    });

    // The real Sync & backup sheet: Sync one tag is the third nearby row, the
    // intro makes no network promise, and the row opens the pane empty.
    testWidgets('the Sync & backup sheet opens Sync one tag', (tester) async {
      await pumpPage(tester, sync: (tag, token, {url, port = 0}) async =>
          const TagSyncResult(0, 0, 0, 0));
      await tester.tap(find.byTooltip('Settings'));
      await settle(tester);
      await tester.tap(find.text('Sync & backup'));
      await settle(tester);
      final titles = tester
          .widgetList<ListTile>(find.byType(ListTile))
          .map((t) => t.title is Text ? (t.title as Text).data : null)
          .whereType<String>()
          .toList();
      final i = titles.indexOf('Show a code');
      expect(titles.sublist(i, i + 3), ['Show a code', 'Scan or type a code', 'Sync one tag']);
      expect(find.textContaining('Nothing leaves your Wi-Fi'), findsNothing);
      await tester.ensureVisible(find.widgetWithText(ListTile, 'Sync one tag'));
      await tester.tap(find.widgetWithText(ListTile, 'Sync one tag'));
      await settle(tester);
      expect(find.byType(AlertDialog), findsOneWidget);
      expect(tester.widget<TextField>(find.widgetWithText(TextField, 'Tag'))
          .controller!.text, '');
    });

    // The row for a device without AIS: the download page as a code and as
    // text, on a small screen too, and Close leaves it.
    testWidgets('the Sync & backup sheet opens Get AIS on the other device',
        (tester) async {
      await pumpPage(tester, sync: (tag, token, {url, port = 0}) async =>
          const TagSyncResult(0, 0, 0, 0));
      await tester.tap(find.byTooltip('Settings'));
      await settle(tester);
      await tester.tap(find.text('Sync & backup'));
      await settle(tester);
      final row = find.widgetWithText(ListTile, 'Get AIS on the other device');
      await tester.ensureVisible(row);
      await tester.tap(row);
      await settle(tester);
      expect(find.byType(GetAisDialog), findsOneWidget);
      expect(tester.getSize(find.byType(QrImageView)), const Size(180, 180));
      expect(find.text('https://github.com/Anode1/ais#download'), findsOneWidget);
      tester.view.physicalSize = const Size(360, 420);
      tester.view.devicePixelRatio = 1;
      addTearDown(tester.view.reset);
      await tester.pump();
      expect(tester.takeException(), isNull);
      await tester.tap(find.text('Close'));
      await settle(tester);
      expect(find.byType(GetAisDialog), findsNothing);
    });
  });
}
