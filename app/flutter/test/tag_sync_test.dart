// Sync one tag (tag_sync.dart, PRIVATE/tag-sync-ui.md): the pane, the two
// confirms, the link parser and the result sentence, all engine-less. Bounded
// pump()s where the page is under test, never pumpAndSettle there.
import 'package:flutter/material.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:ais/ais_ffi.dart';
import 'package:ais/main.dart';
import 'package:ais/tag_sync.dart';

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
      for (final t in ['due:2028', 'two words', 'a,b', '-x', '', 'refused']) {
        await tester.enterText(find.widgetWithText(TextField, 'Tag'), t);
        await tester.pump();
        for (final b in ['Show a code', 'Type the code']) {
          await tester.tap(find.text(b));
          await tester.pumpAndSettle();
          expect(find.text(kTagRefused), findsOneWidget, reason: '"$t" via $b');
          expect(got, 'unset', reason: '"$t" via $b');
        }
      }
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
        'come here. Only this tag goes with them. Nothing is deleted on either '
        'device. This is one round: later changes stay where they are made.');
    expect(tagHostBody('trip', 1, 0), startsWith('1 item tagged trip goes to the other device,'));
    expect(tagHostBody('trip', 0, 0),
        'You have no items tagged trip, so nothing goes from here. The other '
        "device's items tagged trip come here. Nothing is deleted on either device.");
    expect(tagHostBody('trip', 2, 1), endsWith('\n\n1 locked item stays here.'));
    expect(tagHostBody('trip', 2, 4), endsWith('\n\n4 locked items stay here.'));
  });

  testWidgets('the host confirm dialog: Sync TAG?, Cancel, Show a code',
      (tester) async {
    Object? got;
    await host(tester, (ctx) => askTagHost(ctx, 'trip', 2, 1), (v) => got = v);
    expect(find.text('Sync trip?'), findsOneWidget);
    expect(find.text(tagHostBody('trip', 2, 1)), findsOneWidget);
    await tester.tap(find.text('Cancel'));
    await tester.pumpAndSettle();
    expect(got, false);
    await tester.tap(find.text('open'));
    await tester.pumpAndSettle();
    await tester.tap(find.text('Show a code'));
    await tester.pumpAndSettle();
    expect(got, true);
  });

  // The joiner confirm names the tag, the address and the count.
  test('the joiner confirm texts', () {
    expect(tagJoinBody('trip', '192.168.1.5:8766', 3, 0),
        'The other device (192.168.1.5:8766) offers the tag trip. Its items tagged '
        'trip come here, and your 3 items tagged trip go there. Nothing is '
        'deleted on either device.');
    expect(tagJoinBody('trip', 'h:1', 1, 0),
        contains('and your 1 item tagged trip goes there.'));
    expect(tagJoinBody('trip', 'h:1', 0, 0),
        'The other device (h:1) offers the tag trip. Its items tagged trip come '
        'here. You have no items tagged trip, so nothing goes from here. Nothing '
        'is deleted on either device.');
    expect(tagJoinBody('trip', 'h:1', 2, 2), endsWith('\n\n2 locked items stay here.'));
  });

  // Cancel returns without syncing; Sync TAG proceeds.
  testWidgets('the joiner confirm dialog', (tester) async {
    Object? got;
    await host(tester,
        (ctx) => askTagJoin(ctx, 'trip', '192.168.1.5:8766', 3, 0), (v) => got = v);
    expect(find.text('Sync one tag?'), findsOneWidget);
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

  // The result: arrived counts new records and those that gained the tag.
  test('the result sentence', () {
    expect(tagSyncDone('trip', const TagSyncResult(0, 3, 2, 1)),
        'Synced trip. 3 arrived, 3 sent. Nothing was deleted.');
    expect(tagSyncDone('trip', const TagSyncResult(0, 1, 1, 0)),
        'Synced trip. 1 arrived, 1 sent. Nothing was deleted.');
    expect(tagSyncDone('trip', const TagSyncResult(0, 0, 0, 0)),
        'Synced trip. 0 arrived, 0 sent. Nothing was deleted.');
    expect(TagSyncResult.parse('0 4 2 1').sent, 4);
    expect(TagSyncResult.parse('').code, -2);
    expect(TagSyncResult.parse('-3 0 0 0').code, -3);
  });

  // The nearby-device rows keep their order; the new one is third.
  testWidgets('the Sync & backup rows', (tester) async {
    final picked = <String>[];
    await tester.pumpWidget(MaterialApp(
        home: Scaffold(body: Column(children: nearbySyncRows(picked.add)))));
    final titles = tester
        .widgetList<ListTile>(find.byType(ListTile))
        .map((t) => (t.title as Text).data)
        .toList();
    expect(titles, ['Show a code', 'Scan or type a code', 'Sync one tag']);
    expect(find.text('Only the items under one tag, with another device'),
        findsOneWidget);
    for (final t in titles) {
      await tester.tap(find.text(t!));
    }
    expect(picked, ['host', 'join', 'tag']);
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
    expect(items, ['project', 'tag-sync']);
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
}
