// The *Async calls of AisEngine against the real engine: each runs on a handle of
// its own, so the write lock separates it from this isolate. Needs libais.so on
// LD_LIBRARY_PATH (tests/gui/flutter.sh builds it); skipped without.
import 'dart:ffi';
import 'dart:io';

import 'package:ais/ais_ffi.dart';
import 'package:flutter_test/flutter_test.dart';

bool _haveEngine() {
  try {
    DynamicLibrary.open('libais.so');
    return true;
  } catch (_) {
    return false;
  }
}

void main() {
  final skip = _haveEngine() ? null : 'no libais.so';
  late Directory tmp;
  setUp(() => tmp = Directory.systemTemp.createTempSync('ais_isolate_'));
  tearDown(() => tmp.deleteSync(recursive: true));

  test('saves made beside an import share no id with it', () async {
    final eng = AisEngine('${tmp.path}/a');
    final csv = File('${tmp.path}/links.csv')
      ..writeAsStringSync('title,url,time_added,tags,status\n'
          '${[for (var i = 0; i < 6000; i++) 'L$i,https://e.example/$i,1690000000,imp,unread\n'].join()}');
    var running = true;
    final done = eng.importLinksAsync(csv.path).whenComplete(() => running = false);
    var typed = 0;
    while (running) {
      expect(eng.store('mine', 'typed $typed'), greaterThan(0));
      typed++;
      eng.timeline(before: 0, count: 20, from: '', to: '');
      await Future<void>.delayed(const Duration(milliseconds: 1));
    }
    expect((await done).$1, 6000);
    eng.close();
    final ids = [
      for (final l in File('${tmp.path}/a/store').readAsLinesSync()) l.split('|').first
    ];
    expect(typed, greaterThan(1));
    expect(ids.length, 6000 + typed);
    expect(ids.toSet().length, ids.length);
  }, skip: skip);

  test('every background call reaches the engine', () async {
    final a = AisEngine('${tmp.path}/a'), b = AisEngine('${tmp.path}/b');
    a.store('shop', 'milk');
    a.store('shop food', 'bread');
    b.store('town', 'Hotel Danieli');
    const token = '0123456789abcdef0123456789abcdef';
    final host = a.serveAsync(47261, token, bidir: true);
    expect(await b.pullAsync('http://127.0.0.1:47261', token, bidir: true), 0);
    expect(await host, 0);
    expect(a.countLive(), 3);
    final tagHost = a.syncTagAsync('shop', token, port: 47262);
    final joined = await b.syncTagAsync('shop', token, url: 'http://127.0.0.1:47262');
    expect((joined.code, (await tagHost).code), (0, 0));
    expect(await a.tagCountAsync('shop'), (2, 0));
    expect((await a.matchIdsAsync('shop')).$1.length, 2);
    expect(await a.renameTagAsync('food', 'larder'), 1);
    expect(await a.untagAsync('larder'), 1);
    final id = await a.storeEncryptedAsync('pin', 'secret 1', 'pw');
    expect(id, greaterThan(0));
    final locked = a.recall('pin').single.value;
    final (rc, now) = await a.setValueLockedAsync(id, locked, 'secret 2', 'pw');
    expect(rc, 0);
    expect(await a.revealAsync(now!, 'pw'), 'secret 2');
    expect(await a.delIdsAsync([id]), 1);
    expect(await b.delRangeAsync(1, b.nextId()), 3);
    a.close();
    b.close();
  }, skip: skip);
}
