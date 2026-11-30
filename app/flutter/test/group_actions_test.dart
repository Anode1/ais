// Delete all these items and Rename tag: the words, then the two flows with
// the engine's part injected. Bounded pump()s, never pumpAndSettle.
import 'package:flutter/material.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:ais/ais_ffi.dart';
import 'package:ais/group_actions.dart';
import 'package:ais/main.dart';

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
    expect(queryTagCount('Рецепт рецепт'), 2); // only ASCII folds
    expect(deleteAllProblem(42, 42), isNull);
    expect(deleteAllProblem(40, 42), "Couldn't delete 2 of 42 items.");
    expect(deleteAllProblem(-1, 3), "Couldn't delete 3 of 3 items.");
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
}
