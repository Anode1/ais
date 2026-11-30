// Remove tag on a Tags row: the row hides at once, Undo has 5 s, and the
// engine hears of it only when that window closes or the view changes.
import 'package:flutter/material.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:ais/ais_ffi.dart';
import 'package:ais/main.dart';

void main() {
  late List<String> removed;
  late List<TagRow> cloud;

  Future<void> openTags(WidgetTester tester) async {
    removed = [];
    cloud = const [TagRow('home', 3), TagRow('trip', 2)];
    await tester.pumpWidget(MaterialApp(
        home: RecallPage(
      tagLookup: (_) => const [],
      tagCloud: () => cloud,
      recallLookup: (_, __) => const [],
      findLookup: (_) => const [],
      timelineLookup: (_) => const [],
      untagHook: (t) {
        removed.add(t);
        cloud = cloud.where((r) => r.key != t).toList();
        return 2;
      },
    )));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 50));
    await tester.tap(find.descendant(
        of: find.byType(NavigationBar), matching: find.text('Tags')));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 400));
  }

  Future<void> removeTrip(WidgetTester tester) async {
    await tester.tap(find.descendant(
        of: find.widgetWithText(ListTile, 'trip'),
        matching: find.byIcon(Icons.more_vert)));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 400));
    await tester.tap(find.text('Remove tag'));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 800));
  }

  testWidgets('the row hides and the engine waits for the Undo window',
      (tester) async {
    await openTags(tester);
    await removeTrip(tester);
    expect(find.widgetWithText(ListTile, 'trip'), findsNothing);
    expect(find.widgetWithText(ListTile, 'home'), findsOneWidget);
    expect(find.text("Removed tag 'trip'"), findsOneWidget);
    expect(removed, isEmpty);
    await tester.pump(const Duration(seconds: 6));
    await tester.pump(const Duration(seconds: 1));
    expect(removed, ['trip']);
    expect(find.widgetWithText(ListTile, 'trip'), findsNothing);
  });

  testWidgets('Undo brings the row back and the engine is never called',
      (tester) async {
    await openTags(tester);
    await removeTrip(tester);
    await tester.tap(find.text('UNDO'));
    await tester.pump();
    expect(find.widgetWithText(ListTile, 'trip'), findsOneWidget);
    await tester.pump(const Duration(seconds: 8));
    await tester.pump(const Duration(seconds: 1));
    expect(removed, isEmpty);
    expect(find.widgetWithText(ListTile, 'trip'), findsOneWidget);
  });

  testWidgets('leaving the view settles the removal once', (tester) async {
    await openTags(tester);
    await removeTrip(tester);
    await tester.tap(find.descendant(
        of: find.byType(NavigationBar), matching: find.text('Recent')));
    await tester.pump();
    expect(removed, ['trip']);
    await tester.pump(const Duration(seconds: 8));
    await tester.pump(const Duration(seconds: 1));
    expect(removed, ['trip']);
  });
}
