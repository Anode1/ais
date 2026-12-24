// Delete all these items and Rename tag: the words, then the two flows with
// the engine's part injected. Bounded pump()s, never pumpAndSettle.
import 'package:flutter/material.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:ais/ais_ffi.dart';
import 'package:ais/group_actions.dart';
import 'package:ais/main.dart';
import 'package:ais/survival.dart';

Future<void> openTab(WidgetTester tester, String label) async {
  await tester.tap(find.descendant(
      of: find.byType(NavigationBar), matching: find.text(label)));
  await tester.pump();
  await tester.pump(const Duration(milliseconds: 400));
}

Future<void> type(WidgetTester tester, String text) async {
  await tester.enterText(find.byType(TextField).first, text);
  await tester.pump(const Duration(milliseconds: 300));
  await tester.pump();
}

Future<void> settle(WidgetTester tester) async {
  await tester.pump();
  await tester.pump(const Duration(milliseconds: 500));
}

void main() {
  // What the confirm says: the count, the search, the items with other tags,
  // and the text matches left out.
  test('the words of Delete all these items', () {
    expect(deleteAllBody(42, 'trip'),
        'The 42 items found by trip are deleted here, and on your other devices at the next sync.');
    expect(deleteAllBody(2, 'trip', others: 1), endsWith(' 1 of them also has other tags.'));
    expect(deleteAllBody(9, 'trip', others: 7), endsWith(' 7 of them also have other tags.'));
    expect(deleteAllBody(9, 'trip', others: 7, textRows: true),
        endsWith(' 7 of them also have other tags. The items found by their text stay.'));
    expect(deleteAllBody(1, 'trip'), startsWith('The 1 item found by trip is deleted here'));
    expect(queryWords(' work  trip italy ', any: false), 'work trip italy');
    expect(queryWords('trip italy', any: true), 'trip or italy');
    expect(queryTagCount('trip Trip italy'), 2);
    expect(queryTagCount('Рецепт рецепт'), 1);
    expect(deleteAllProblem(42, 42), isNull);
    expect(deleteAllProblem(40, 42), "Couldn't delete 2 of 42 items.");
    expect(deleteAllProblem(-1, 3), "Couldn't delete 3 of 3 items.");
  });

  // The same sum over every letter as the engine's test (c/tests.c).
  test('foldKey is the fold of the engine', () {
    var sum = 0;
    for (var c = 0; c < 0x3000; c++) {
      final k = String.fromCharCode(c);
      sum = (sum * 31 + (r'./\'.contains(k) ? k : foldKey(k)).runes.single) & 0xFFFFFFFF;
    }
    expect(sum, 1221838772);
    // what the name of a tag's folder cannot hold
    expect(foldKey(r'TCP/ip a\b .hid v1.2'), 'tcp_ip a_b _hid v1.2');
  });

  // The set that is asked about: each record once though a record with two
  // links has two lines, only the project's records in an any-tag search, and
  // the count of records carrying more tags than the search names.
  test('the set from the engine lines', () {
    expect(recallLineIds('1|rome\n1|rome2\n2|venice\n\nx|bad\n'), [1, 1, 2]);
    expect(timelineTagCounts('3|2026-01-01T00:00:00Z|trip italy|a|b\n2|2026-01-01T00:00:00Z|trip|v\n1|ts||no tags\nbad\n'),
        {3: 2, 2: 1, 1: 0});
    { final r = matchSet([1, 1, 2]); expect(r.$1, [1, 2]); expect(r.$2, 0); }
    { final r = matchSet([1, 1, 2, 3], tagCounts: {1: 1, 2: 3, 3: 2}, named: 1); expect(r.$1, [1, 2, 3]); expect(r.$2, 2); }
    { final r = matchSet([1, 2, 3], tagCounts: {2: 2}, scoped: true); expect(r.$1, [2]); expect(r.$2, 0); }
    { final r = matchSet([1, 2], tagCounts: {}, named: 1); expect(r.$1, [1, 2]); expect(r.$2, 0); } // no tag line: not counted
    expect(queryWords('trip italy', any: true, scope: 'work'), 'trip or italy in work');
    expect(queryWords('work trip', any: false, scope: 'work'), 'work trip');
  });

  // Synonyms are one tag to a search and to what counts tags.
  test('the words and the sums of Synonyms', () {
    final syn = synonymLines('pass password pwd\npapers статьи\n');
    expect(synonymsOf(syn, 'PASSWORD'), ['pass', 'pwd']);
    expect(synonymsOf(syn, 'home'), isEmpty);
    expect(synonymLines(''), isEmpty);
    expect(alsoSynonyms(syn, ['Pass']), ' (also password, pwd)');
    expect(alsoSynonyms(syn, ['home']), '');
    expect(keysHold('bank Pwd', 'pass', syn), isTrue);
    expect(keysHold('bank passwords', 'pass', syn), isFalse);
    expect(keysHold('bank pwd', 'pass'), isFalse);
    expect(queryTagCount('pass password bank', syn), 2);
    expect(queryWords('pass bank', any: false, syn: syn), 'pass bank (also password, pwd)');
    expect(queryWords('pwd Password', any: false, syn: syn), 'pwd Password (also pass)');
    expect(queryWords('bank trip', any: true, scope: 'papers', syn: syn),
        'bank or trip in papers (also статьи)');
    expect(timelineTagCounts('3|ts|pass password|a\n2|ts|pwd bank|v\n', syn), {3: 1, 2: 2});
    expect(synonymHint(syn, 'New', null), 'No item is tagged new yet.');
    expect(synonymHint(syn, 'Papers', 1), 'papers has 1 item. Its synonyms come too: статьи.');
    expect(synonymHint(syn, 'pass', 2), 'pass has 2 items. Its synonyms come too: password, pwd.');
    expect(synonymProblem(0), isNull);
    expect(synonymProblem(-1), "Couldn't save that.");
    expect(synonymProblem(-2), 'At most 32 tags can be synonyms.');
    final net = synonymLines('net tcp_ip\n');
    expect(queryWords('tcp/ip', any: false, syn: net), 'tcp/ip (also net)');
    expect(keysHold('net', 'tcp/ip', net), isTrue);
    expect(timelineTagCounts('3|ts|tcp/ip net|a\n', net), {3: 1});
    expect(renameJoins('pass', 'pwd', 2, syn),
        'pwd already has 2 items. The items tagged pass join them. '
        'A search for pass still finds its items.');
    expect(renameJoins('pass', 'pwd', null, syn), 'A search for pass still finds its items.');
    expect(renameJoins('pass', 'new', null, syn), isNull);
  });

  // The engine's rule for a new tag name, checked before the engine is asked.
  test('what Rename tag takes', () {
    expect(renameCheck('trip', ''), RenameCheck.same);
    expect(renameCheck('trip', 'trip'), RenameCheck.same);
    expect(renameCheck('trip', 'TRIP'), RenameCheck.same);
    expect(renameCheck('trip', 'travel'), RenameCheck.ok);
    expect(renameCheck('trip', 'due:2027-01-01'), RenameCheck.ok);
    expect(renameCheck('trip', 'my trip'), RenameCheck.notOneTag);
    expect(renameCheck('trip', 'a,b'), RenameCheck.notOneTag);
    expect(renameCheck('trip', 'a|b'), RenameCheck.notOneTag);
    expect(renameCheck('trip', '-x'), RenameCheck.notOneTag);
    expect(renameCheck('trip', 'a b'), RenameCheck.notOneTag);
    expect(renameCheck('trip', 'я' * 127), RenameCheck.ok); // 254 bytes
    expect(renameCheck('trip', 'я' * 128), RenameCheck.notOneTag); // 256
    expect(renameJoins('trip', 'travel', 12),
        'travel already has 12 items. The items tagged trip join them.');
    expect(renameJoins('trip', 'travel', 1),
        'travel already has 1 item. The items tagged trip join them.');
  });

  group('Synonyms', () {
    late String lines;
    late List<(String, String?)> asked;
    late int answer;
    late List<Hit> hits;

    Future<void> start(WidgetTester tester) async {
      await tester.pumpWidget(MaterialApp(
          home: RecallPage(
        tagLookup: (p) => [for (final t in ['pass', 'password']) if (t.startsWith(p)) t],
        tagCloud: () => const [TagRow('pass', 3), TagRow('password', 2), TagRow('home', 1)],
        recallLookup: (_, __) => hits,
        findLookup: (_) => const [],
        timelineLookup: (_) => const [],
        synonymsLookup: () => lines,
        matchIds: (_, __) => ([for (final h in hits) h.id], 0),
        tagCount: (_) => (3, 0),
        syncTag: (_, __, {url, port = 0}) async => throw 'no sync here',
        renameHook: (old, to) { // the engine's rule: the new name takes the old one's place
          lines = 'code password\n';
          return 3;
        },
        synonymHook: (t, other) {
          asked.add((t, other));
          if (answer == 0) {
            final g = lines.trim().split(' ').where((k) => k != t).toList();
            lines = other != null ? 'pass password\n' : g.length < 2 ? '' : '${g.join(' ')}\n';
          }
          return answer;
        },
      )));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 50));
    }

    Future<void> open(WidgetTester tester, String tag) async {
      await start(tester);
      await openTab(tester, 'Tags');
      await tester.tap(find.byTooltip('Actions for $tag'));
      await settle(tester);
      await tester.tap(find.text('Synonyms'));
      await settle(tester);
    }

    setUp(() {
      lines = '';
      asked = [];
      answer = 0;
      hits = const [];
    });

    // each name keeps its place whatever way its letters run
    Finder row(String tag, String others) =>
        find.text('\u2068$tag\u2069  = \u2068$others\u2069');
    Finder field() => find.descendant(
        of: find.byType(AlertDialog), matching: find.byType(TextField));
    bool addOn(WidgetTester tester) =>
        tester.widget<FilledButton>(find.widgetWithText(FilledButton, 'Add')).onPressed != null;

    // Typed, checked, added; the row names the synonym when the dialog closes,
    // with its own count.
    testWidgets('one is added', (tester) async {
      await open(tester, 'pass');
      expect(find.text('Synonyms of pass'), findsOneWidget);
      expect(find.textContaining('A search for one finds the items of all.'), findsOneWidget);
      expect(addOn(tester), isFalse);
      await tester.enterText(field(), 'PASS');
      await tester.pump();
      expect(addOn(tester), isFalse);
      await tester.enterText(field(), 'two words');
      await tester.pump();
      expect(find.text(renameNotOneTag), findsOneWidget);
      expect(addOn(tester), isFalse);
      await tester.enterText(field(), 'Password');
      await tester.pump();
      expect(find.text('password has 2 items.'), findsOneWidget);
      await tester.tap(find.widgetWithText(FilledButton, 'Add'));
      await settle(tester);
      expect(asked, [('pass', 'Password')]);
      expect(find.widgetWithText(InputChip, 'password'), findsOneWidget);
      expect(tester.widget<TextField>(field()).controller!.text, '');
      await tester.enterText(field(), 'password');
      await tester.pump();
      expect(addOn(tester), isFalse); // it is one already
      await tester.tap(find.text('Close'));
      await settle(tester);
      expect(row('pass', 'password'), findsOneWidget);
      expect(row('password', 'pass'), findsOneWidget);
      expect(find.text('3'), findsOneWidget);
    });

    // The cross takes that tag out of the group.
    testWidgets('one is removed', (tester) async {
      lines = 'pass password\n';
      await open(tester, 'pass');
      await tester.tap(find.byTooltip('Remove password'));
      await settle(tester);
      expect(asked, [('password', null)]);
      expect(find.byType(InputChip), findsNothing);
      await tester.tap(find.text('Close'));
      await settle(tester);
      expect(find.text('pass'), findsOneWidget);
    });

    testWidgets('a due date is none', (tester) async {
      await open(tester, 'pass');
      await tester.enterText(field(), 'Due:2027-01');
      await tester.pump();
      expect(find.text('A due date has no synonyms.'), findsOneWidget);
      expect(addOn(tester), isFalse);
    });

    // Typing a tag's synonym in the Tags filter shows the tag too.
    testWidgets('the filter of the tags reads them', (tester) async {
      lines = 'home house\n';
      await start(tester);
      await openTab(tester, 'Tags');
      await type(tester, 'hous');
      expect(row('home', 'house'), findsOneWidget);
      expect(find.byTooltip('Actions for pass'), findsNothing);
      await tester.tap(find.byTooltip('Actions for home'));
      await settle(tester);
      await tester.tap(find.text('Synonyms'));
      await settle(tester);
      lines = '';
      await tester.tap(find.byTooltip('Remove house'));
      await settle(tester);
      await tester.tap(find.text('Close'));
      await settle(tester);
      expect(find.byTooltip('Actions for home'), findsNothing);
    });

    // A search says whose items it read; its menu opens the synonyms of the one
    // tag, and the search follows a change.
    testWidgets('from a search', (tester) async {
      lines = 'pass password\n';
      hits = const [Hit(1, 'one'), Hit(2, 'two')];
      await start(tester);
      await openTab(tester, 'Search');
      await type(tester, 'pass');
      expect(find.text('Also the items tagged password.'), findsOneWidget);
      await tester.tap(find.byTooltip('Actions for these results'));
      await settle(tester);
      await tester.tap(find.text('Synonyms of pass'));
      await settle(tester);
      expect(find.text('Synonyms of pass'), findsOneWidget);
      await tester.enterText(field(), 'Password');
      await tester.pump();
      expect(addOn(tester), isFalse);
      await tester.tap(find.byTooltip('Remove password'));
      await settle(tester);
      await tester.enterText(field(), 'password');
      await tester.pump();
      expect(find.text('password has 2 items.'), findsOneWidget); // counts, though Tags was never open
      hits = const [Hit(1, 'one')];
      await tester.tap(find.text('Close'));
      await settle(tester);
      expect(find.textContaining('Also the items tagged'), findsNothing);
      expect(find.text('two'), findsNothing);
      await type(tester, 'pass home');
      hits = const [Hit(1, 'one'), Hit(2, 'two')];
      await type(tester, 'home pass');
      await tester.tap(find.byTooltip('Actions for these results'));
      await settle(tester);
      expect(find.textContaining('Synonyms of'), findsNothing);
      expect(find.text('Delete all these items'), findsOneWidget);
    });

    // The next chip slides under the finger: a double tap takes one out, and
    // what was typed stays.
    testWidgets('a double tap on a cross', (tester) async {
      lines = 'pass password pwd pwz\n';
      await open(tester, 'pass');
      await tester.enterText(field(), 'home');
      await tester.tap(find.byTooltip('Remove password'));
      await tester.pump(const Duration(milliseconds: 100));
      await tester.tap(find.byTooltip('Remove pwd'));
      await tester.pump(const Duration(milliseconds: 100));
      expect(asked, [('password', null)]);
      expect(tester.widget<TextField>(field()).controller!.text, 'home');
      await tester.pump(const Duration(milliseconds: 400));
      await tester.tap(find.byTooltip('Remove pwd'));
      await settle(tester);
      expect(asked, [('password', null), ('pwd', null)]);
    });

    // A small phone, the keyboard up: a suggestion that appears is in view.
    testWidgets('above the keyboard', (tester) async {
      tester.view.devicePixelRatio = 1;
      tester.view.physicalSize = const Size(360, 640);
      addTearDown(tester.view.reset);
      lines = 'accesscode credentials key login pass passcode passphrase pin\n';
      await open(tester, 'pass');
      await tester.ensureVisible(field());
      await tester.tap(field());
      tester.view.viewInsets = const FakeViewPadding(bottom: 280);
      await settle(tester);
      await tester.enterText(field(), 'passw');
      await tester.pump(const Duration(milliseconds: 150));
      await settle(tester);
      final chip = find.descendant(
          of: find.byType(TagSuggestRow), matching: find.text('password'));
      expect(chip.hitTestable(), findsOneWidget);
      expect(find.text('No item is tagged passw yet.').hitTestable(), findsOneWidget);
      expect(tester.getBottomLeft(chip).dy, lessThan(360));
    });

    // Opened on a tag whose rename waits in its Undo window: the rename is
    // settled first, so the dialog and the rows have the group it made.
    testWidgets('after a rename', (tester) async {
      lines = 'pass password\n';
      await open(tester, 'pass');
      await tester.tap(find.text('Close'));
      await settle(tester);
      await tester.tap(find.byTooltip('Actions for pass'));
      await settle(tester);
      await tester.tap(find.text('Rename tag'));
      await settle(tester);
      await tester.enterText(field(), 'code');
      await tester.pump();
      await tester.tap(find.widgetWithText(FilledButton, 'Rename'));
      await settle(tester);
      expect(row('code', 'password'), findsOneWidget);
      await tester.tap(find.byTooltip('Actions for code'));
      await settle(tester);
      await tester.tap(find.text('Synonyms'));
      await settle(tester);
      expect(find.widgetWithText(InputChip, 'password'), findsOneWidget);
      expect(find.widgetWithText(InputChip, 'pass'), findsNothing);
      await tester.tap(find.text('Close'));
      await settle(tester);
      expect(row('code', 'password'), findsOneWidget);
      expect(row('password', 'code'), findsOneWidget);
    });

    // A refusal says why, and what was typed stays; typing again clears it.
    testWidgets('a refusal', (tester) async {
      answer = -2;
      await open(tester, 'home');
      await tester.enterText(field(), 'house');
      await tester.pump();
      await tester.testTextInput.receiveAction(TextInputAction.done);
      await settle(tester);
      expect(find.text('At most 32 tags can be synonyms.'), findsOneWidget);
      expect(tester.widget<TextField>(field()).controller!.text, 'house');
      await tester.enterText(field(), 'houses');
      await settle(tester);
      expect(find.text('At most 32 tags can be synonyms.'), findsNothing);
      expect(find.text('No item is tagged houses yet.'), findsOneWidget);
    });

    // Each question says what the synonyms add to it.
    testWidgets('in the questions', (tester) async {
      lines = 'pass password\n';
      hits = const [Hit(1, 'one'), Hit(2, 'two')];
      await start(tester);
      await openTab(tester, 'Search');
      await type(tester, 'pass');
      await tester.tap(find.byTooltip('Actions for these results'));
      await settle(tester);
      await tester.tap(find.text('Delete all these items'));
      await settle(tester);
      expect(find.textContaining('The 2 items found by pass (also password) are deleted'),
          findsOneWidget);
      await tester.tap(find.text('Cancel'));
      await settle(tester);
      await openTab(tester, 'Tags');
      await tester.tap(find.byTooltip('Actions for pass'));
      await settle(tester);
      await tester.tap(find.text('Rename tag'));
      await settle(tester);
      await tester.enterText(field(), 'password');
      await tester.pump();
      expect(find.text(renameJoins('pass', 'password', 2, synonymLines(lines))!), findsOneWidget);
      await tester.tap(find.text('Cancel'));
      await settle(tester);
      await tester.tap(find.byTooltip('Actions for pass'));
      await settle(tester);
      await tester.tap(find.text('Sync this tag'));
      await settle(tester);
      await tester.tap(find.text('Show a code'));
      await settle(tester);
      expect(find.textContaining('The items tagged password stay here.'), findsOneWidget);
      await tester.tap(find.text('Cancel').last);
      await settle(tester);
    });

    // A project's Recent has the items of its synonyms.
    testWidgets('in a project', (tester) async {
      await tester.pumpWidget(MaterialApp(
          home: RecallPage(
        tagCloud: () => const [TagRow('pass', 1), TagRow('password', 1), TagRow('home', 1)],
        synonymsLookup: () => 'pass password\n',
        survival: SurvivalHarness(
            dir: '/nonexistent',
            timeline: () => const [
                  TlRow(1, '2026-10-28T10:00:00Z', 'pass', 'one'),
                  TlRow(2, '2026-10-27T10:00:00Z', 'password', 'two'),
                  TlRow(3, '2026-10-26T10:00:00Z', 'home', 'three'),
                ],
            countLive: () => 3,
            store: (_, __) => 1,
            pickAndRestore: () async => null),
      )));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 50));
      await openTab(tester, 'Tags');
      await tester.tap(find.byTooltip('Actions for pass'));
      await settle(tester);
      await tester.tap(find.text('Make it the project'));
      await settle(tester);
      await openTab(tester, 'Recent');
      expect(find.text('one'), findsOneWidget);
      expect(find.text('two'), findsOneWidget);
      expect(find.text('three'), findsNothing);
    });

    // The tag itself is not offered.
    testWidgets('a tap on a suggestion adds it', (tester) async {
      await open(tester, 'pass');
      await tester.enterText(field(), 'pas');
      await tester.pump(const Duration(milliseconds: 150));
      await tester.pump();
      expect(find.descendant(of: find.byType(TagSuggestRow), matching: find.text('pass')),
          findsNothing);
      await tester.tap(find.descendant(
          of: find.byType(TagSuggestRow), matching: find.text('password')));
      await settle(tester);
      expect(asked, [('pass', 'password')]);
      expect(find.widgetWithText(InputChip, 'password'), findsOneWidget);
      expect(tester.widget<TextField>(field()).controller!.text, '');
    });
  });

  group('Rename tag', () {
    late List<(String, String)> renamed;
    late List<TagRow> cloud;

    Future<void> openTags(WidgetTester tester) async {
      renamed = [];
      cloud = const [TagRow('home', 3), TagRow('trp', 2), TagRow('travel', 12)];
      await tester.pumpWidget(MaterialApp(
          home: RecallPage(
        tagLookup: (_) => const [],
        tagCloud: () => cloud,
        recallLookup: (_, __) => const [],
        findLookup: (_) => const [],
        timelineLookup: (_) => const [],
        renameHook: (old, to) {
          renamed.add((old, to));
          final had = cloud.any((r) => r.key == to);
          cloud = [
            for (final r in cloud)
              if (r.key != old) r else if (!had) TagRow(to, r.count)
          ];
          return 2;
        },
      )));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 50));
      await openTab(tester, 'Tags');
    }

    Future<void> openDialog(WidgetTester tester) async {
      await tester.tap(find.descendant(
          of: find.widgetWithText(ListTile, 'trp'),
          matching: find.byIcon(Icons.more_vert)));
      await settle(tester);
      await tester.tap(find.text('Rename tag'));
      await settle(tester);
    }

    Finder field() => find.descendant(
        of: find.byType(AlertDialog), matching: find.byType(TextField));
    bool renameOn(WidgetTester tester) =>
        tester.widget<FilledButton>(find.widgetWithText(FilledButton, 'Rename')).onPressed != null;

    // The button is off for the same name and for text that is not one tag,
    // and the dialog says when the new name already has items.
    testWidgets('the dialog checks the name', (tester) async {
      await openTags(tester);
      await openDialog(tester);
      expect(find.text('Rename trp'), findsOneWidget);
      expect(tester.widget<TextField>(field()).controller!.text, 'trp');
      expect(tester.widget<TextField>(field()).autocorrect, isFalse);
      expect(renameOn(tester), isFalse);
      await tester.enterText(field(), 'my trip');
      await tester.pump();
      expect(find.text(renameNotOneTag), findsOneWidget);
      expect(renameOn(tester), isFalse);
      await tester.enterText(field(), 'Travel');
      await tester.pump();
      expect(find.text('travel already has 12 items. The items tagged trp join them.'),
          findsOneWidget);
      expect(renameOn(tester), isTrue);
      await tester.enterText(field(), 'trip');
      await tester.pump();
      expect(find.textContaining('already has'), findsNothing);
      expect(renameOn(tester), isTrue);
      await tester.tap(find.text('Cancel'));
      await settle(tester);
      expect(find.widgetWithText(ListTile, 'trp'), findsOneWidget);
      await tester.pump(const Duration(seconds: 7));
      expect(renamed, isEmpty);
    });

    // The row takes the new name at once; the engine hears after the window.
    testWidgets('the row shows the new name and the engine waits', (tester) async {
      await openTags(tester);
      await openDialog(tester);
      await tester.enterText(field(), 'trip');
      await tester.pump();
      await tester.tap(find.widgetWithText(FilledButton, 'Rename'));
      await settle(tester);
      expect(find.widgetWithText(ListTile, 'trp'), findsNothing);
      expect(find.widgetWithText(ListTile, 'trip'), findsOneWidget);
      expect(find.text('Renamed trp to trip'), findsOneWidget);
      expect(renamed, isEmpty);
      await tester.pump(const Duration(seconds: 6));
      await tester.pump(const Duration(seconds: 1));
      expect(renamed, [('trp', 'trip')]);
      expect(find.widgetWithText(ListTile, 'trip'), findsOneWidget);
      expect(find.widgetWithText(ListTile, 'trp'), findsNothing);
    });

    testWidgets('Undo puts the old name back and the engine is never called',
        (tester) async {
      await openTags(tester);
      await openDialog(tester);
      await tester.enterText(field(), 'trip');
      await tester.pump();
      await tester.tap(find.widgetWithText(FilledButton, 'Rename'));
      await settle(tester);
      await tester.tap(find.text('UNDO'));
      await tester.pump();
      expect(find.widgetWithText(ListTile, 'trp'), findsOneWidget);
      expect(find.widgetWithText(ListTile, 'trip'), findsNothing);
      await tester.pump(const Duration(seconds: 8));
      await tester.pump(const Duration(seconds: 1));
      expect(renamed, isEmpty);
    });

    // The engine refused: the old row is back and the app says so.
    testWidgets('a refused rename says so and keeps the row', (tester) async {
      await openTags(tester);
      await tester.pumpWidget(MaterialApp(
          home: RecallPage(
        key: const ValueKey('refuse'),
        tagLookup: (_) => const [],
        tagCloud: () => cloud,
        recallLookup: (_, __) => const [],
        findLookup: (_) => const [],
        timelineLookup: (_) => const [],
        renameHook: (_, __) => -1,
      )));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 50));
      await openTab(tester, 'Tags');
      await openDialog(tester);
      await tester.enterText(field(), 'trip');
      await tester.pump();
      await tester.tap(find.widgetWithText(FilledButton, 'Rename'));
      await settle(tester);
      await tester.pump(const Duration(seconds: 6));
      await tester.pump(const Duration(seconds: 1));
      expect(find.text("Couldn't rename that tag."), findsOneWidget);
      expect(find.widgetWithText(ListTile, 'trp'), findsOneWidget);
      expect(find.widgetWithText(ListTile, 'trip'), findsNothing);
    });

    // The project's row is pinned first; inside the Undo window it follows
    // the same rule as any row, and the project takes the new name after.
    testWidgets('the project row shows the new name and the project follows',
        (tester) async {
      await openTags(tester);
      await tester.tap(find.descendant(
          of: find.widgetWithText(ListTile, 'trp'),
          matching: find.byIcon(Icons.more_vert)));
      await settle(tester);
      await tester.tap(find.text('Make it the project'));
      await settle(tester);
      await tester.pump(const Duration(seconds: 6)); // its own toast goes
      await openDialog(tester);
      await tester.enterText(field(), 'Рим'); // the tag's name is in small letters
      await tester.pump();
      await tester.tap(find.widgetWithText(FilledButton, 'Rename'));
      await settle(tester);
      expect(find.widgetWithText(ListTile, 'trp'), findsNothing);
      expect(find.widgetWithText(ListTile, 'рим'), findsOneWidget);
      await tester.pump(const Duration(seconds: 6));
      await tester.pump(const Duration(seconds: 1));
      expect(renamed, [('trp', 'Рим')]);
      expect(find.widgetWithText(ListTile, 'trp'), findsNothing);
      await tester.tap(find.descendant(
          of: find.widgetWithText(ListTile, 'рим'),
          matching: find.byIcon(Icons.more_vert)));
      await settle(tester);
      expect(find.text('Leave project'), findsOneWidget);
    });

    // Into a tag that has its own row: the old row hides, the other stays.
    testWidgets('renaming into an existing tag hides the old row', (tester) async {
      await openTags(tester);
      await openDialog(tester);
      await tester.enterText(field(), 'travel');
      await tester.pump();
      await tester.tap(find.widgetWithText(FilledButton, 'Rename'));
      await settle(tester);
      expect(find.widgetWithText(ListTile, 'trp'), findsNothing);
      expect(find.widgetWithText(ListTile, 'travel'), findsOneWidget);
      await openTab(tester, 'Recent'); // moving on settles it at once
      expect(renamed, [('trp', 'travel')]);
    });
  });

  group('Delete all these items', () {
    late List<List<int>> deleted;
    late List<Hit> hits;
    late int asked;

    Future<void> search(WidgetTester tester,
        {List<Hit>? found, List<Hit> text = const []}) async {
      deleted = [];
      asked = 0;
      hits = found ?? const [Hit(1, 'rome'), Hit(2, 'venice'), Hit(3, 'milan')];
      await tester.pumpWidget(MaterialApp(
          home: RecallPage(
        tagLookup: (_) => const [],
        tagCloud: () => const [TagRow('trip', 3)],
        recallLookup: (_, __) => hits,
        findLookup: (_) => text,
        timelineLookup: (_) => const [],
        // the search matches five items; three are loaded
        matchIds: (sent, any) {
          asked++;
          return ([for (final h in hits) h.id, 8, 9], 2);
        },
        deleteIdsHook: (ids) {
          deleted.add(ids);
          hits = hits.where((h) => !ids.contains(h.id)).toList();
          return ids.length;
        },
      )));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 50));
      await openTab(tester, 'Search');
      await type(tester, 'trip');
    }

    Future<void> openConfirm(WidgetTester tester) async {
      await tester.tap(find.byTooltip('Actions for these results'));
      await settle(tester);
      await tester.tap(find.text('Delete all these items'));
      await settle(tester);
    }

    // One result needs no set action: its own menu deletes it.
    testWidgets('the count opens a menu from two results up', (tester) async {
      await search(tester, found: const [Hit(1, 'rome')]);
      expect(find.text('1 result'), findsOneWidget);
      expect(find.byTooltip('Actions for these results'), findsNothing);
      await search(tester);
      expect(find.text('3 results'), findsOneWidget);
      expect(find.byTooltip('Actions for these results'), findsOneWidget);
    });

    // The question counts the whole search, not the loaded rows.
    testWidgets('the confirm counts every match; Cancel deletes nothing',
        (tester) async {
      await search(tester);
      await openConfirm(tester);
      expect(asked, 1);
      expect(find.text('Delete 5 items?'), findsOneWidget);
      expect(
          find.text('The 5 items found by trip are deleted here, and on your '
              'other devices at the next sync. 2 of them also have other tags.'),
          findsOneWidget);
      await tester.tap(find.text('Cancel'));
      await settle(tester);
      expect(find.text('rome'), findsOneWidget);
      await tester.pump(const Duration(seconds: 10));
      expect(deleted, isEmpty);
    });

    testWidgets('the rows leave at once and the engine waits 8 s', (tester) async {
      await search(tester);
      await openConfirm(tester);
      await tester.tap(find.text('Delete 5 items'));
      await settle(tester);
      expect(find.text('rome'), findsNothing);
      expect(find.text('venice'), findsNothing);
      expect(find.text('Deleted 5 items'), findsOneWidget);
      await tester.pump(const Duration(seconds: 6));
      expect(deleted, isEmpty);
      await tester.pump(const Duration(seconds: 3));
      await tester.pump(const Duration(seconds: 1));
      expect(deleted, [
        [1, 2, 3, 8, 9]
      ]);
    });

    testWidgets('Undo brings the rows back and nothing is deleted', (tester) async {
      await search(tester);
      await openConfirm(tester);
      await tester.tap(find.text('Delete 5 items'));
      await settle(tester);
      await tester.tap(find.text('UNDO'));
      await settle(tester);
      expect(find.text('rome'), findsOneWidget);
      expect(find.text('milan'), findsOneWidget);
      await tester.pump(const Duration(seconds: 10));
      await tester.pump(const Duration(seconds: 1));
      expect(deleted, isEmpty);
    });

    // A search typed inside the window must not show the rows again, and
    // moving to another view sends the delete at once, one time.
    testWidgets('hidden while pending; a view change settles it once',
        (tester) async {
      await search(tester);
      await openConfirm(tester);
      await tester.tap(find.text('Delete 5 items'));
      await settle(tester);
      await type(tester, 'trip ');
      expect(find.text('rome'), findsNothing);
      expect(deleted, isEmpty);
      await openTab(tester, 'Recent');
      expect(deleted.length, 1);
      await tester.pump(const Duration(seconds: 10));
      await tester.pump(const Duration(seconds: 1));
      expect(deleted.length, 1);
    });

    // A dialog above the page may write when it closes, so the delete waits
    // for it; it is sent once the page is on top again.
    testWidgets('the delete waits while a dialog is open', (tester) async {
      await search(tester);
      await openConfirm(tester);
      await tester.tap(find.text('Delete 5 items'));
      await settle(tester);
      showDialog<void>(
          context: tester.element(find.byType(NavigationBar)),
          builder: (_) => const AlertDialog(title: Text('something else')));
      await settle(tester);
      await tester.pump(const Duration(seconds: 12));
      expect(deleted, isEmpty);
      Navigator.of(tester.element(find.text('something else'))).pop();
      await settle(tester);
      await tester.pump(const Duration(seconds: 1));
      await tester.pump(const Duration(seconds: 1));
      expect(deleted.length, 1);
    });

    // Items found only by their text are not in the set, and the confirm says so.
    testWidgets('text matches stay and are named', (tester) async {
      await search(tester, text: const [Hit(7, 'a trip to the bank')]);
      await openConfirm(tester);
      expect(find.textContaining('The items found by their text stay.'), findsOneWidget);
      await tester.tap(find.text('Delete 5 items'));
      await settle(tester);
      expect(find.text('a trip to the bank'), findsOneWidget);
      expect(find.text('rome'), findsNothing);
    });
  });

  group('the tags of a search page (ais_embed_keys_many lines)', () {
    test('one id per line, keys after the bar, none is an empty string', () {
      expect(keysManyLines('1|trip italy\n2|\n17|a_b\n'),
          {1: 'trip italy', 2: '', 17: 'a_b'});
    });
    test('a line that is not id|keys is skipped, so that id is asked for alone', () {
      expect(keysManyLines('x|trip\n|trip\n0|trip\n-3|trip\nno bar\n4|ok'), {4: 'ok'});
      expect(keysManyLines(''), isEmpty);
    });
  });
}
