// The host's waiting dialog (Show a code, and a tag sync's): it lays out and
// paints its QR code. A widget test because only a sync that holds the engine
// opens it: a dialog-level `scrollable: true` once left it blank on a device
// while every other test stayed green.
import 'package:ais/main.dart';
import 'package:flutter/material.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:qr_flutter/qr_flutter.dart';

void main() {
  const link = 'ais://sync?host=192.168.68.119%3A8766&token=b5c729c18af153969283bd112f83bc58';
  const cmd = 'http://192.168.68.119:8766\ncode: b5c729c18af153969283bd112f83bc58\n\n'
      'desktop:  ais --sync http://192.168.68.119:8766 --token b5c729c18af153969283bd112f83bc58';

  Future<void> open(WidgetTester tester, Size screen) async {
    tester.view.physicalSize = screen;
    tester.view.devicePixelRatio = 1;
    addTearDown(tester.view.reset);
    await tester.pumpWidget(MaterialApp(
        home: Scaffold(body: syncWaitDialogForTest(qrData: link, command: cmd))));
    await tester.pump();
  }

  testWidgets('a phone screen: the QR is laid out at its size, with the words around it',
      (tester) async {
    await open(tester, const Size(411, 914));
    expect(tester.takeException(), isNull);
    expect(tester.getSize(find.byType(QrImageView)), const Size(180, 180));
    expect(find.text('Show a code'), findsOneWidget);
    expect(find.text('Only the items tagged trip. Nothing is deleted.'), findsOneWidget);
    expect(find.text('Waiting for the other device...'), findsOneWidget);
    expect(find.text('Hide'), findsOneWidget);
  });

  testWidgets('a short screen: no overflow, the content scrolls to its last line',
      (tester) async {
    await open(tester, const Size(360, 420));
    expect(tester.takeException(), isNull);
    expect(tester.getSize(find.byType(QrImageView)), const Size(180, 180));
    await tester.scrollUntilVisible(
        find.text('Keep AIS open until the other device has joined.'), 80,
        scrollable: find.byType(Scrollable).first);
    expect(tester.takeException(), isNull);
    expect(find.text('Hide'), findsOneWidget);
  });
}
