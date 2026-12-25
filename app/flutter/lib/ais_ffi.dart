// ais_ffi.dart -- Dart FFI binding to the AIS C engine (see ../../../c/embed.h).
// Marshals strings across the boundary; same `id|value` contract as the CLI.
import 'dart:convert' show utf8;
import 'dart:ffi';
import 'dart:io' show Platform;
import 'dart:isolate';
import 'package:ffi/ffi.dart';
import 'group_actions.dart';

// --- C signatures (native) and their Dart shapes -------------------------
// A C `long` is bound as Long, never as a fixed 64-bit integer. It is 32 bits
// on armeabi-v7a, where a 64-bit argument shifts every argument after it, and
// on 64-bit Windows, where a 64-bit return reads 32 bits the engine never set.
// tests/ffi-abi.sh fails on the fixed-width type names.
/// An engine string as Dart text. The engine stores any bytes (a CSV imported
/// in a Windows codepage, a record synced from a Latin-1 terminal), and the
/// strict decode threw on one such record for the whole page it was on, which
/// the app reported as an index it could not open. A bad byte becomes U+FFFD.
String engineText(Pointer<Utf8> p) =>
    utf8.decode(p.cast<Uint8>().asTypedList(p.length), allowMalformed: true);

typedef _OpenC = Pointer<Void> Function(Pointer<Utf8>);
typedef _OpenD = Pointer<Void> Function(Pointer<Utf8>);
// (handle, keys, or_mode, after_id, count) -- keyset page for infinite scroll
typedef _RecallPageC = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>, Int32, Long, Int32);
typedef _RecallPageD = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>, int, int, int);
typedef _FindC = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>);
typedef _FindD = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>);
typedef _StoreC = Long Function(Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>);
typedef _StoreD = int Function(Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>);
typedef _StoreEncC = Long Function(Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>, Pointer<Utf8>);
typedef _StoreEncD = int Function(Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>, Pointer<Utf8>);
typedef _RevealC = Pointer<Utf8> Function(Pointer<Utf8>, Pointer<Utf8>);
typedef _RevealD = Pointer<Utf8> Function(Pointer<Utf8>, Pointer<Utf8>);
typedef _DisplayC = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>);
typedef _DisplayD = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>);
typedef _DelC = Int32 Function(Pointer<Void>, Long);
typedef _DelD = int Function(Pointer<Void>, int);
typedef _UpdateC = Int32 Function(Pointer<Void>, Long, Pointer<Utf8>);
typedef _UpdateD = int Function(Pointer<Void>, int, Pointer<Utf8>);
typedef _SetValTextC = Int32 Function(
    Pointer<Void>, Long, Pointer<Utf8>, Pointer<Utf8>, Pointer<Utf8>, Int32);
typedef _SetValTextD = int Function(
    Pointer<Void>, int, Pointer<Utf8>, Pointer<Utf8>, Pointer<Utf8>, int);
typedef _SetValLockedC = Int32 Function(Pointer<Void>, Long, Pointer<Utf8>,
    Pointer<Utf8>, Pointer<Utf8>, Pointer<Utf8>, Int32);
typedef _SetValLockedD = int Function(Pointer<Void>, int, Pointer<Utf8>,
    Pointer<Utf8>, Pointer<Utf8>, Pointer<Utf8>, int);
typedef _PullC = Int32 Function(Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>);
typedef _PullD = int Function(Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>);
typedef _ServeC = Int32 Function(Pointer<Void>, Int32, Pointer<Utf8>);
typedef _ServeD = int Function(Pointer<Void>, int, Pointer<Utf8>);
typedef _UntagC = Int32 Function(Pointer<Void>, Pointer<Utf8>); // (handle, tag)
typedef _UntagD = int Function(Pointer<Void>, Pointer<Utf8>);
typedef _SynListC = Pointer<Utf8> Function(Pointer<Void>);
typedef _RenameC = Int32 Function(Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>); // (handle, tag, to)
typedef _RenameD = int Function(Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>);
typedef _TagCountC = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>); // (handle, tag)
typedef _TagCountD = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>);
typedef _ServeTagC = Pointer<Utf8> Function(Pointer<Void>, Int32, Pointer<Utf8>, Pointer<Utf8>);
typedef _ServeTagD = Pointer<Utf8> Function(Pointer<Void>, int, Pointer<Utf8>, Pointer<Utf8>);
typedef _PullTagC = Pointer<Utf8> Function(
    Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>, Pointer<Utf8>);
typedef _PullTagD = Pointer<Utf8> Function(
    Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>, Pointer<Utf8>);
typedef _BundleC = Int32 Function(Pointer<Void>, Pointer<Utf8>);   // (handle, path)
typedef _BundleD = int Function(Pointer<Void>, Pointer<Utf8>);
// (handle, path, marker out-buffer, its size)
typedef _LinksC = Long Function(Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>, IntPtr);
typedef _LinksD = int Function(Pointer<Void>, Pointer<Utf8>, Pointer<Utf8>, int);
typedef _NextIdC = Long Function(Pointer<Void>);                 // (handle)
typedef _NextIdD = int Function(Pointer<Void>);
typedef _FoldC = Int32 Function(Pointer<Void>, Pointer<Utf8>, Int32); // (handle, path, force)
typedef _FoldD = int Function(Pointer<Void>, Pointer<Utf8>, int);
typedef _CountC = Long Function(Pointer<Void>);                  // (handle)
typedef _CountD = int Function(Pointer<Void>);
typedef _CompactC = Int32 Function(Pointer<Void>, Int32);         // (handle, forget)
typedef _CompactD = int Function(Pointer<Void>, int);
typedef _FreeC = Void Function(Pointer<Utf8>);
typedef _FreeD = void Function(Pointer<Utf8>);
typedef _CloseC = Void Function(Pointer<Void>);
typedef _CloseD = void Function(Pointer<Void>);
typedef _TimelineC = Pointer<Utf8> Function(Pointer<Void>, Long, Int32, Pointer<Utf8>, Pointer<Utf8>);
typedef _TimelineD = Pointer<Utf8> Function(Pointer<Void>, int, int, Pointer<Utf8>, Pointer<Utf8>);
// (handle, key, before, count, from, to) -- the timeline page under one tag
typedef _TimelineKeyC = Pointer<Utf8> Function(
    Pointer<Void>, Pointer<Utf8>, Long, Int32, Pointer<Utf8>, Pointer<Utf8>);
typedef _TimelineKeyD = Pointer<Utf8> Function(
    Pointer<Void>, Pointer<Utf8>, int, int, Pointer<Utf8>, Pointer<Utf8>);
// (handle, today): the rows under an elapsed due:DATE key, id ascending
typedef _DueC = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>);
typedef _DueD = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>);
// (handle, after_count, after_key, count) -- keyset page over the tag cloud
typedef _TagsPageC = Pointer<Utf8> Function(Pointer<Void>, Long, Pointer<Utf8>, Int32);
typedef _TagsPageD = Pointer<Utf8> Function(Pointer<Void>, int, Pointer<Utf8>, int);
typedef _TagsPrefixC = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>, Int32);
typedef _TagsPrefixD = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>, int);
typedef _KeysC = Pointer<Utf8> Function(Pointer<Void>, Long);
typedef _KeysD = Pointer<Utf8> Function(Pointer<Void>, int);
typedef _KeysManyC = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>);
typedef _KeysManyD = Pointer<Utf8> Function(Pointer<Void>, Pointer<Utf8>);
typedef _DefaultSetC = Int32 Function(Pointer<Utf8>);
typedef _DefaultSetD = int Function(Pointer<Utf8>);
typedef _LocateC = Int32 Function(Pointer<Utf8>, IntPtr);     // (out, outsz)
typedef _LocateD = int Function(Pointer<Utf8>, int);
// const char *ais_version(void) -- a static string in the library, NOT freed.
typedef _VersionC = Pointer<Utf8> Function();
typedef _VersionD = Pointer<Utf8> Function();

/// One recall hit: the record id (the handle for delete/update) and its value.
class Hit {
  final int id;
  final String value;
  const Hit(this.id, this.value);
}

/// One timeline row: the record id (the paging cursor and delete/update handle),
/// its save time (empty if undated), its keys, value.
class TlRow {
  final int id;
  final String ts, keys, value;
  const TlRow(this.id, this.ts, this.keys, this.value);
}

class TagRow {
  final String key;
  final int count;
  const TagRow(this.key, this.count);
}

// Free a native copy of a password or of a secret's text, zeroed first.
void _wipeFree(Pointer<Utf8> s) {
  final b = s.cast<Uint8>();
  for (var i = 0; b[i] != 0; i++) {
    b[i] = 0;
  }
  calloc.free(s);
}

DynamicLibrary _load() {
  if (Platform.isAndroid || Platform.isLinux) return DynamicLibrary.open('libais.so');
  if (Platform.isWindows) return DynamicLibrary.open('ais.dll');
  // iOS / macOS: the C is statically linked into the app binary.
  if (Platform.isIOS || Platform.isMacOS) return DynamicLibrary.process();
  throw UnsupportedError('AIS: unsupported platform');
}

/// A tag sync's outcome, from the engine's "<code> <sent> <arrived> <tagged>".
class TagSyncResult {
  final int code, sent, arrived, tagged;
  const TagSyncResult(this.code, this.sent, this.arrived, this.tagged);
  // Text that does not parse (null: the engine returned NULL, out of memory)
  // reads as no peer.
  static TagSyncResult parse(String? text) {
    final f = (text ?? '').trim().split(' ').map(int.tryParse).toList();
    if (f.length < 4 || f.contains(null)) return const TagSyncResult(-2, 0, 0, 0);
    return TagSyncResult(f[0]!, f[1]!, f[2]!, f[3]!);
  }
}

/// A tag count from the engine's "<records> <locked>": null when it does not
/// parse (null: the engine refused the tag, or ran out of memory).
(int, int)? parseTagCount(String? text) {
  final f = (text ?? '').trim().split(' ');
  if (f.length < 2) return null;
  final n = int.tryParse(f[0]), l = int.tryParse(f[1]);
  return (n == null || l == null) ? null : (n, l);
}

/// Index resolution and saved-default, independent of an open handle: the app
/// finds the index the CLI would, and persists a new choice, before opening
/// anything. No env vars; the C resolves home via the OS.
class AisIndex {
  static final DynamicLibrary _lib = _load();
  static final _LocateD _locate =
      _lib.lookupFunction<_LocateC, _LocateD>('ais_embed_locate');
  static final _DefaultSetD _defaultSet =
      _lib.lookupFunction<_DefaultSetC, _DefaultSetD>('ais_embed_default_set');

  /// Does [url] name a host outside the private networks (sync_url_is_local
  /// answering 0)? A join asks first, because it sends this device's items to
  /// that host: all of them, or a tag sync's one tag.
  /// False for a local address and for one that does not parse: the join
  /// reports a bad address itself.
  static bool urlIsFar(String url) {
    final fn = _lib.lookupFunction<Int32 Function(Pointer<Utf8>),
        int Function(Pointer<Utf8>)>('ais_embed_url_is_local');
    final u = url.toNativeUtf8();
    try {
      return fn(u) == 0;
    } finally {
      calloc.free(u);
    }
  }

  /// The index a bare run would use (nearest .ais/, ~/.ais/config, else ~/.ais),
  /// or null if it cannot be resolved.
  static String? locate() {
    final buf = calloc<Uint8>(4096);
    try {
      final rc = _locate(buf.cast<Utf8>(), 4096);
      return rc == 0 ? engineText(buf.cast<Utf8>()) : null;
    } finally {
      calloc.free(buf);
    }
  }

  /// Persist [dir] as the saved default index (~/.ais/config). True on success.
  static bool setDefault(String dir) {
    final d = dir.toNativeUtf8();
    try {
      return _defaultSet(d) == 0;
    } finally {
      calloc.free(d);
    }
  }

  /// The version of the ENGINE this build actually links, e.g. "0.4.0" -- not the
  /// app's version; a Flutter bundle can ship a stale libais.
  ///
  /// Null when the loaded library does not export `ais_version`: older engines do
  /// not, so it is looked up lazily and per call rather than as a `static final`,
  /// whose eager binding would throw at field initialization and take the whole
  /// class with it. The returned `const char *` is a static string owned by the
  /// library: read it, never free it.
  static String? engineVersion() {
    try {
      final p = _lib.lookupFunction<_VersionC, _VersionD>('ais_version')();
      if (p == nullptr) return null;
      final v = engineText(p);
      return v.isEmpty ? null : v;
    } catch (_) {
      return null; // symbol absent (ArgumentError) or the library would not load
    }
  }
}

/// A handle to one on-disk index. Open once, recall/store many times, close.
class AisEngine {
  final DynamicLibrary _lib = _load();
  late final Pointer<Void> _h;
  late final _OpenD _open = _lib.lookupFunction<_OpenC, _OpenD>('ais_embed_open');
  // recall()/tags() go through the paged entry points (after 0, count 0 = the
  // whole set), so only the *_page C symbols are bound for them.
  late final _RecallPageD _recallPage =
      _lib.lookupFunction<_RecallPageC, _RecallPageD>('ais_embed_recall_page');
  late final _FindD _find = _lib.lookupFunction<_FindC, _FindD>('ais_embed_find');
  late final _StoreD _store = _lib.lookupFunction<_StoreC, _StoreD>('ais_embed_store');
  late final _StoreEncD _storeEnc =
      _lib.lookupFunction<_StoreEncC, _StoreEncD>('ais_embed_store_encrypted');
  late final _RevealD _reveal =
      _lib.lookupFunction<_RevealC, _RevealD>('ais_embed_reveal');
  late final _DisplayD _displayFn =
      _lib.lookupFunction<_DisplayC, _DisplayD>('ais_embed_display');
  late final _FreeD _free = _lib.lookupFunction<_FreeC, _FreeD>('ais_embed_free');
  late final _CloseD _close = _lib.lookupFunction<_CloseC, _CloseD>('ais_embed_close');
  late final _TimelineD _timelineFn =
      _lib.lookupFunction<_TimelineC, _TimelineD>('ais_embed_timeline');
  late final _TimelineKeyD _timelineKeyFn =
      _lib.lookupFunction<_TimelineKeyC, _TimelineKeyD>('ais_embed_timeline_key');
  late final _DueD _dueFn = _lib.lookupFunction<_DueC, _DueD>('ais_embed_due');
  late final _TagsPageD _tagsPageFn =
      _lib.lookupFunction<_TagsPageC, _TagsPageD>('ais_embed_tags_page');
  late final _TagsPrefixD _tagsPrefixFn =
      _lib.lookupFunction<_TagsPrefixC, _TagsPrefixD>('ais_embed_tags_prefix');
  late final _KeysD _keysFn = _lib.lookupFunction<_KeysC, _KeysD>('ais_embed_keys');
  late final _KeysManyD _keysManyFn =
      _lib.lookupFunction<_KeysManyC, _KeysManyD>('ais_embed_keys_many');
  late final _DelD _del = _lib.lookupFunction<_DelC, _DelD>('ais_embed_del');
  late final _UpdateD _update = _lib.lookupFunction<_UpdateC, _UpdateD>('ais_embed_update');
  late final _UntagD _untag = _lib.lookupFunction<_UntagC, _UntagD>('ais_embed_untag');
  late final _RenameD _rename =
      _lib.lookupFunction<_RenameC, _RenameD>('ais_embed_rename_tag');
  late final _SynListC _synListFn =
      _lib.lookupFunction<_SynListC, _SynListC>('ais_embed_synonyms');
  late final _RenameD _synAdd =
      _lib.lookupFunction<_RenameC, _RenameD>('ais_embed_synonym_add');
  late final _UntagD _synDel =
      _lib.lookupFunction<_UntagC, _UntagD>('ais_embed_synonym_del');
  late final _SetValTextD _setValueText =
      _lib.lookupFunction<_SetValTextC, _SetValTextD>('ais_embed_set_value_text');
  late final _DisplayD _docReadFn =
      _lib.lookupFunction<_DisplayC, _DisplayD>('ais_embed_doc_read');
  late final _BundleD _exportBundle =
      _lib.lookupFunction<_BundleC, _BundleD>('ais_embed_export_bundle');
  late final _BundleD _importBundle =
      _lib.lookupFunction<_BundleC, _BundleD>('ais_embed_import_bundle');
  late final _BundleD _syncFolder =
      _lib.lookupFunction<_BundleC, _BundleD>('ais_embed_sync_folder');
  late final _CountD _count = _lib.lookupFunction<_CountC, _CountD>('ais_embed_count');
  late final _NextIdD _nextId =
      _lib.lookupFunction<_NextIdC, _NextIdD>('ais_embed_next_id');
  late final _CompactD _compact = _lib.lookupFunction<_CompactC, _CompactD>('ais_embed_compact');

  AisEngine(String indexDir) {
    final dir = indexDir.toNativeUtf8();
    _h = _open(dir);
    calloc.free(dir);
    if (_h == nullptr) throw Exception('AIS: cannot open index at $indexDir');
  }

  /// Recall the records filed under [keys]. orMode false = AND, true = OR.
  List<Hit> recall(String keys, {bool orMode = false}) =>
      recallPage(keys, orMode: orMode); // whole set (after 0, count 0)

  /// A recall page: the [count] records under [keys] with id > [after], ids
  /// ascending. after <= 0 starts from the first; pass the largest id shown to
  /// page on. A page shorter than [count] means there are no more. count <= 0
  /// returns the whole match set (what [recall] does).
  List<Hit> recallPage(String keys, {bool orMode = false, int after = 0, int count = 0}) {
    // try/finally frees the input AND the engine's result buffer on a throw.
    Pointer<Utf8> k = nullptr, p = nullptr;
    try {
      k = keys.toNativeUtf8();
      p = _recallPage(_h, k, orMode ? 1 : 0, after, count);
      if (p == nullptr) return const [];
      return engineText(p)
          .split('\n')
          .where((l) => l.isNotEmpty)
          .map((l) {
            final i = l.indexOf('|'); // split the "id|value" line (value may hold '|')
            if (i < 0) return Hit(0, l);
            return Hit(int.tryParse(l.substring(0, i)) ?? 0, l.substring(i + 1));
          })
          .toList();
    } finally {
      if (k != nullptr) calloc.free(k);
      if (p != nullptr) _free(p);
    }
  }

  /// Content search: the records whose VALUE contains [needle] (a plain
  /// substring, case ignored), for a "forgot the key" fallback.
  List<Hit> find(String needle) {
    Pointer<Utf8> n = nullptr, p = nullptr;
    try {
      n = needle.toNativeUtf8();
      p = _find(_h, n);
      if (p == nullptr) return const [];
      return engineText(p)
          .split('\n')
          .where((l) => l.isNotEmpty)
          .map((l) {
            final i = l.indexOf('|'); // split the "id|value" line (value may hold '|')
            if (i < 0) return Hit(0, l);
            return Hit(int.tryParse(l.substring(0, i)) ?? 0, l.substring(i + 1));
          })
          .toList();
    } finally {
      if (n != nullptr) calloc.free(n);
      if (p != nullptr) _free(p);
    }
  }

  /// A timeline page: [count] records, newest save time first, after the row [before].
  /// before <= 0 starts from the newest; pass the last row's id to page on. A
  /// page shorter than [count] means there are no more. [from]/[to] are
  /// "YYYY-MM-DD" bounds (inclusive; '' = open); a bounded range drops dateless
  /// records. The range is held constant while paging on [before]. A non-empty
  /// [key] restricts the page to the records filed under that one tag (the
  /// project's Recent); paging and the range work the same.
  List<TlRow> timeline(
      {int before = 0, int count = 0, String from = '', String to = '', String key = ''}) {
    Pointer<Utf8> f = nullptr, t = nullptr, k = nullptr, p = nullptr;
    try {
      f = from.toNativeUtf8();
      t = to.toNativeUtf8();
      if (key.isEmpty) {
        p = _timelineFn(_h, before, count, f, t);
      } else {
        k = key.toNativeUtf8();
        p = _timelineKeyFn(_h, k, before, count, f, t);
      }
      if (p == nullptr) return const [];
      return _rows(engineText(p));
    } finally {
      if (f != nullptr) calloc.free(f);
      if (t != nullptr) calloc.free(t);
      if (k != nullptr) calloc.free(k);
      if (p != nullptr) _free(p);
    }
  }

  // "id|ts|keys|value" lines, the timeline's and the due list's shape.
  static List<TlRow> _rows(String s) =>
      s.split('\n').where((l) => l.isNotEmpty).map((l) {
        final a = l.indexOf('|'),
            b = l.indexOf('|', a + 1),
            c = l.indexOf('|', b + 1); // value may contain '|', so take the rest
        return TlRow(int.tryParse(l.substring(0, a)) ?? 0,
            l.substring(a + 1, b), l.substring(b + 1, c), l.substring(c + 1));
      }).toList();

  /// The due rows: every live record under an elapsed due:DATE key, once each,
  /// id ascending, in the timeline's row shape. [today] is "YYYY-MM-DD" in the
  /// app's local time ('' = the engine's own local day); pass the app's so the
  /// two agree on the day.
  List<TlRow> due({String today = ''}) {
    final d = today.toNativeUtf8();
    Pointer<Utf8> p = nullptr;
    try {
      p = _dueFn(_h, d);
      if (p == nullptr) return const [];
      return _rows(engineText(p));
    } finally {
      calloc.free(d);
      if (p != nullptr) _free(p);
    }
  }

  /// Every distinct key with its record count, busiest first.
  List<TagRow> tags() => tagsPage(); // whole cloud, no cursor

  /// A tag page: up to [count] tags after the ([afterCount], [afterKey]) cursor
  /// in busiest-first order. afterKey '' is the first page; pass the last row's
  /// count+key to page on. count <= 0 returns the whole cloud (what [tags] does).
  List<TagRow> tagsPage({int afterCount = 0, String afterKey = '', int count = 0}) {
    Pointer<Utf8> ak = nullptr, p = nullptr;
    try {
      ak = afterKey.toNativeUtf8();
      p = _tagsPageFn(_h, afterCount, ak, count);
      if (p == nullptr) return const [];
      return _tagRows(engineText(p));
    } finally {
      if (ak != nullptr) calloc.free(ak);
      if (p != nullptr) _free(p);
    }
  }

  /// The busiest [count] (1..32) tags beginning with [prefix], in
  /// any case. The engine reads only the shard the prefix lives in, so
  /// this costs by the keys sharing the prefix, not by the index.
  List<TagRow> tagsPrefix(String prefix, {int count = 6}) {
    Pointer<Utf8> pf = nullptr, p = nullptr;
    try {
      pf = prefix.toNativeUtf8();
      p = _tagsPrefixFn(_h, pf, count);
      if (p == nullptr) return const [];
      return _tagRows(engineText(p));
    } finally {
      if (pf != nullptr) calloc.free(pf);
      if (p != nullptr) _free(p);
    }
  }

  // "count|key\n" lines, the row format both tag entry points emit.
  static List<TagRow> _tagRows(String s) =>
      s.split('\n').where((l) => l.isNotEmpty).map((l) {
        final i = l.indexOf('|');
        return TagRow(l.substring(i + 1), int.tryParse(l.substring(0, i)) ?? 0);
      }).toList();

  /// [keysOf] for a page of rows: the engine reads every tag's list once for
  /// all of [ids], where keysOf reads them once per id (1 s for 100 rows on
  /// 3,000 records under 400 tags). An id the engine did not answer is absent
  /// from the map, and the caller asks keysOf for it.
  Map<int, String> keysOfMany(Iterable<int> ids) {
    final out = <int, String>{};
    final want = ids.where((i) => i > 0).toSet().toList();
    for (var at = 0; at < want.length; at += keysManyMax) {
      final arg = want.skip(at).take(keysManyMax).join(' ').toNativeUtf8();
      final p = _keysManyFn(_h, arg);
      malloc.free(arg);
      if (p == nullptr) continue;
      try {
        out.addAll(keysManyLines(engineText(p)));
      } finally {
        _free(p);
      }
    }
    return out;
  }

  /// Record [id]'s keys as one space-separated string, for a chip editor. '' if
  /// the record has no keys or the id is unknown/deleted.
  String keysOf(int id) {
    final p = _keysFn(_h, id);
    if (p == nullptr) return '';
    try {
      return engineText(p);
    } finally {
      _free(p);
    }
  }

  /// Store [value] under [keys]; returns the record id, or -1 on error.
  int store(String keys, String value) {
    Pointer<Utf8> k = nullptr, v = nullptr;
    try {
      k = keys.toNativeUtf8();
      v = value.toNativeUtf8();
      return _store(_h, k, v);
    } finally {
      if (k != nullptr) calloc.free(k);
      if (v != nullptr) calloc.free(v);
    }
  }

  /// Store [value] under [keys], ENCRYPTED under [passphrase] (the "aisc:"
  /// marker). Returns the record id, or -1 (error, or crypto not built).
  int storeEncrypted(String keys, String value, String passphrase) {
    Pointer<Utf8> k = nullptr, v = nullptr, p = nullptr;
    try {
      k = keys.toNativeUtf8();
      v = value.toNativeUtf8();
      p = passphrase.toNativeUtf8();
      return _storeEnc(_h, k, v, p);
    } finally {
      if (k != nullptr) calloc.free(k);
      if (v != nullptr) calloc.free(v);
      if (p != nullptr) _wipeFree(p);
    }
  }

  /// Decrypt a marked ("aisc:") [value] under [passphrase]; returns the
  /// cleartext, or null (wrong passphrase, or not an inline secret).
  String? reveal(String value, String passphrase) {
    Pointer<Utf8> v = nullptr, p = nullptr, r = nullptr;
    try {
      v = value.toNativeUtf8();
      p = passphrase.toNativeUtf8();
      r = _reveal(v, p);
      if (r == nullptr) return null;
      return engineText(r);
    } finally {
      if (v != nullptr) calloc.free(v);
      if (p != nullptr) _wipeFree(p);
      if (r != nullptr) _free(r);
    }
  }

  /// Resolve [value] to the text to SHOW: a document blob's content (bounded),
  /// else [value] verbatim. Blob resolution lives in the C engine, so the app
  /// never reads blob files itself.
  String display(String value) {
    Pointer<Utf8> v = nullptr, p = nullptr;
    try {
      v = value.toNativeUtf8();
      p = _displayFn(_h, v);
      if (p == nullptr) return value;
      return engineText(p);
    } finally {
      if (v != nullptr) calloc.free(v);
      if (p != nullptr) _free(p);
    }
  }

  /// [storeEncrypted] off the UI isolate: the Argon2 KDF is ~1s. The engine handle
  /// is shared across isolates (same process), so it is passed by address.
  Future<int> storeEncryptedAsync(String keys, String value, String passphrase) {
    final addr = _h.address;
    return Isolate.run(() {
      final lib = _load();
      final fn =
          lib.lookupFunction<_StoreEncC, _StoreEncD>('ais_embed_store_encrypted');
      Pointer<Utf8> k = nullptr, v = nullptr, p = nullptr;
      try {
        k = keys.toNativeUtf8();
        v = value.toNativeUtf8();
        p = passphrase.toNativeUtf8();
        return fn(Pointer<Void>.fromAddress(addr), k, v, p);
      } finally {
        if (k != nullptr) calloc.free(k);
        if (v != nullptr) _wipeFree(v);
        if (p != nullptr) _wipeFree(p);
      }
    });
  }

  /// [reveal] off the UI isolate (the decrypt KDF is ~1s). No handle needed.
  Future<String?> revealAsync(String value, String passphrase) {
    return Isolate.run(() {
      final lib = _load();
      final fn = lib.lookupFunction<_RevealC, _RevealD>('ais_embed_reveal');
      final freeFn = lib.lookupFunction<_FreeC, _FreeD>('ais_embed_free');
      Pointer<Utf8> v = nullptr, p = nullptr, r = nullptr;
      try {
        v = value.toNativeUtf8();
        p = passphrase.toNativeUtf8();
        r = fn(v, p);
        if (r == nullptr) return null;
        return engineText(r);
      } finally {
        if (v != nullptr) calloc.free(v);
        if (p != nullptr) _wipeFree(p);
        if (r != nullptr) freeFn(r);
      }
    });
  }

  /// Pull + merge a peer's `ais --export --serve` over the LAN (sync: Receive);
  /// with [bidir], a peer's `ais --sync --serve`, and ours goes back.
  /// Runs off the UI isolate (it blocks on the network). Returns 0 = merged,
  /// 1 = HALF done (bidir only: we merged theirs, they did not get ours),
  /// -1 = bad URL/args, -2 = could not connect / wrong token / timeout.
  Future<int> pullAsync(String url, String token, {bool bidir = false}) {
    final addr = _h.address;
    final name = bidir ? 'ais_embed_sync_pull' : 'ais_embed_pull';
    return Isolate.run(() {
      final lib = _load();
      final fn = lib.lookupFunction<_PullC, _PullD>(name);
      Pointer<Utf8> u = nullptr, t = nullptr;
      try {
        u = url.toNativeUtf8();
        t = token.toNativeUtf8();
        return fn(Pointer<Void>.fromAddress(addr), u, t);
      } finally {
        if (u != nullptr) calloc.free(u);
        if (t != nullptr) calloc.free(t);
      }
    });
  }

  /// Serve this index to one LAN peer that pulls with `ais --import` (sync:
  /// Send); with [bidir], a peer running `ais --sync`, and theirs comes back.
  /// Blocks up to ~300s for one peer, so run it off the UI isolate.
  /// Returns 0 = a peer pulled and merged, 1 = HALF done (bidir only: they got
  /// ours, we did not get theirs), 2 = one more round needed (bidir only: a
  /// record here outlived a delete from this round), -1 = bad args, -2 = no
  /// peer completed (timeout / wrong token / error), -3 = the port is already
  /// in use.
  Future<int> serveAsync(int port, String token, {bool bidir = false}) {
    final addr = _h.address;
    final name = bidir ? 'ais_embed_sync_serve' : 'ais_embed_serve';
    return Isolate.run(() {
      final lib = _load();
      final fn = lib.lookupFunction<_ServeC, _ServeD>(name);
      Pointer<Utf8> t = nullptr;
      try {
        t = token.toNativeUtf8();
        return fn(Pointer<Void>.fromAddress(addr), port, t);
      } finally {
        if (t != nullptr) calloc.free(t);
      }
    });
  }

  /// What a sync of [tag] would move from here: (records, locked), the locked
  /// ones staying behind. Null for a tag no tag sync takes (empty, over 255
  /// bytes, a blank, comma or '|', a leading '-', a due: tag): the engine's
  /// rule, ais_scope_key_ok. Off the UI isolate: it walks the whole store.
  Future<(int, int)?> tagCountAsync(String tag) {
    final addr = _h.address;
    return Isolate.run(() {
      final lib = _load();
      final fn = lib.lookupFunction<_TagCountC, _TagCountD>('ais_embed_tag_count');
      final freeFn = lib.lookupFunction<_FreeC, _FreeD>('ais_embed_free');
      Pointer<Utf8> t = nullptr, r = nullptr;
      try {
        t = tag.toNativeUtf8();
        r = fn(Pointer<Void>.fromAddress(addr), t);
        return parseTagCount(r == nullptr ? null : engineText(r));
      } finally {
        if (t != nullptr) calloc.free(t);
        if (r != nullptr) freeFn(r);
      }
    });
  }

  /// One tag sync, hosting ([url] null: wait on [port]) or joining [url], off
  /// the UI isolate. Returns (code, sent, arrived, tagged): code as
  /// [serveAsync] / [pullAsync] (0, 1 half, 2 again, -1 bad args, -2 no peer or
  /// wrong code or wrong tag, -3 port busy); arrived counts new records,
  /// tagged the records already here that gained the tag or came back.
  Future<TagSyncResult> syncTagAsync(String tag, String token,
      {String? url, int port = 0}) {
    final addr = _h.address;
    return Isolate.run(() {
      final lib = _load();
      final freeFn = lib.lookupFunction<_FreeC, _FreeD>('ais_embed_free');
      Pointer<Utf8> t = nullptr, g = nullptr, u = nullptr, r = nullptr;
      try {
        t = token.toNativeUtf8();
        g = tag.toNativeUtf8();
        final h = Pointer<Void>.fromAddress(addr);
        if (url == null) {
          r = lib.lookupFunction<_ServeTagC, _ServeTagD>('ais_embed_sync_serve_tag')(
              h, port, t, g);
        } else {
          u = url.toNativeUtf8();
          r = lib.lookupFunction<_PullTagC, _PullTagD>('ais_embed_sync_pull_tag')(
              h, u, t, g);
        }
        return TagSyncResult.parse(r == nullptr ? null : engineText(r));
      } finally {
        if (t != nullptr) calloc.free(t);
        if (g != nullptr) calloc.free(g);
        if (u != nullptr) calloc.free(u);
        if (r != nullptr) freeFn(r);
      }
    });
  }

  /// Write the WHOLE index to [path] as a PLAINTEXT bundle (no passphrase).
  /// Encrypted values stay opaque (already ciphertext in the store). File I/O
  /// only, no network. Returns 0 = written, -1 = bad args / write error.
  int exportBundle(String path) {
    final p = path.toNativeUtf8();
    try {
      return _exportBundle(_h, p);
    } finally {
      calloc.free(p);
    }
  }

  /// How many LIVE records this index holds; -1 on error.
  int countLive() => _count(_h);

  /// Rewrite the index without the deleted records, reclaiming their space and
  /// sweeping any document file they left behind. Atomic; an interrupted run is
  /// rolled back at the next open. Returns 0, or -1 on error.
  ///
  /// [forget] also drops the delete FACTS, which stops them travelling: a device
  /// that has not synced since can then push the deleted records back. The app
  /// never passes true without asking first.
  int compact({bool forget = false}) => _compact(_h, forget ? 1 : 0);

  /// Read the plaintext bundle at [path] and merge it into this index (same
  /// last-writer-wins as LAN sync). Returns the C int: 0 = merged, -1 = I/O /
  /// bad args / malformed, -2 = version mismatch (old/newer file).
  int importBundle(String path) {
    final p = path.toNativeUtf8();
    try {
      return _importBundle(_h, p);
    } finally {
      calloc.free(p);
    }
  }

  /// The id the next new record gets; -1 on error. Read before and after an
  /// import, the two bound the ids it created (see [importLinksAsync]).
  int nextId() => _nextId(_h);

  /// File the links in [path] (a browser's bookmarks file, or the CSV Pocket,
  /// Instapaper or Raindrop export) off the UI isolate: a big export blocks for
  /// seconds. Returns the records put (>= 0; a link already here merges and
  /// still counts) with the batch's marker key, or -1 (unreadable, or no temp
  /// file), -2 no url column, -4 UTF-16 text, -5 a zip, with an empty marker.
  Future<(int, String)> importLinksAsync(String path) {
    final addr = _h.address;
    return Isolate.run(() {
      final lib = _load();
      final fn = lib.lookupFunction<_LinksC, _LinksD>('ais_embed_import_links');
      final p = path.toNativeUtf8();
      final m = calloc<Uint8>(32);
      try {
        final rc = fn(Pointer<Void>.fromAddress(addr), p, m.cast<Utf8>(), 32);
        return (rc, rc >= 0 ? engineText(m.cast<Utf8>()) : '');
      } finally {
        calloc.free(p);
        calloc.free(m);
      }
    });
  }

  /// Remove [tag] from every record under it; the records stay. Returns how
  /// many lost the tag, -1 on error. On the calling isolate: for the moments
  /// that cannot wait (the app leaving, a sync about to start).
  int untag(String tag) {
    final t = tag.toNativeUtf8();
    try {
      return _untag(_h, t);
    } finally {
      calloc.free(t);
    }
  }

  /// [untag] off the UI isolate: the engine's cost is quadratic in the records
  /// under the tag, about 2 s for 5,000 on a desktop.
  Future<int> untagAsync(String tag) {
    final addr = _h.address;
    return Isolate.run(() {
      final lib = _load();
      final fn = lib.lookupFunction<_UntagC, _UntagD>('ais_embed_untag');
      final t = tag.toNativeUtf8();
      try {
        return fn(Pointer<Void>.fromAddress(addr), t);
      } finally {
        calloc.free(t);
      }
    });
  }

  /// The groups of synonyms, one a line, a space between the tags.
  String synonyms() {
    final p = _synListFn(_h);
    if (p == nullptr) return '';
    try {
      return engineText(p);
    } finally {
      _free(p);
    }
  }

  /// Make [other] a synonym of [tag]; with [other] null take [tag] out of its
  /// group. 0, 1 when it had none, -1 on error, -2 when the group is full, -3
  /// for a name that is not one tag. One line is written: on the calling isolate.
  int setSynonym(String tag, String? other) {
    final t = tag.toNativeUtf8(), o = (other ?? '').toNativeUtf8();
    try {
      return other == null ? _synDel(_h, t) : _synAdd(_h, t, o);
    } finally {
      calloc.free(t);
      calloc.free(o);
    }
  }

  /// Rename [tag] to [to] on every record under it. Returns how many records
  /// were renamed, -1 on error or a [to] that is not one tag. On the calling
  /// isolate, as [untag].
  int renameTag(String tag, String to) {
    final t = tag.toNativeUtf8(), n = to.toNativeUtf8();
    try {
      return _rename(_h, t, n);
    } finally {
      calloc.free(t);
      calloc.free(n);
    }
  }

  /// [renameTag] off the UI isolate: the same cost as [untagAsync].
  Future<int> renameTagAsync(String tag, String to) {
    final addr = _h.address;
    return Isolate.run(() {
      final lib = _load();
      final fn = lib.lookupFunction<_RenameC, _RenameD>('ais_embed_rename_tag');
      final t = tag.toNativeUtf8(), n = to.toNativeUtf8();
      try {
        return fn(Pointer<Void>.fromAddress(addr), t, n);
      } finally {
        calloc.free(t);
        calloc.free(n);
      }
    });
  }

  /// Every record a search matches, to the end of its pages, off the UI
  /// isolate: the set "Delete all these items" asks about. [keys] is the query
  /// as sent, [orMode] the any-tag switch; with [scope] set only the records
  /// filed under it count (how an any-tag search inside a project is
  /// filtered). The second number is how many of them carry more than [named]
  /// tags (0 = do not count). A record with several links is one id. The tags
  /// come from the timeline of one tag (one store pass a page), not a lookup
  /// per record, which costs a store scan each.
  Future<(List<int>, int)> matchIdsAsync(String keys,
      {bool orMode = false,
      String scope = '',
      int named = 0,
      Synonyms syn = const {}}) {
    final addr = _h.address;
    return Isolate.run(() {
      final lib = _load();
      final page = lib.lookupFunction<_RecallPageC, _RecallPageD>('ais_embed_recall_page');
      final tl = lib.lookupFunction<_TimelineKeyC, _TimelineKeyD>('ais_embed_timeline_key');
      final freeFn = lib.lookupFunction<_FreeC, _FreeD>('ais_embed_free');
      final h = Pointer<Void>.fromAddress(addr);
      const step = 500;
      final found = <int>[];
      final k = keys.toNativeUtf8();
      try {
        for (var after = 0;;) {
          final p = page(h, k, orMode ? 1 : 0, after, step);
          if (p == nullptr) break;
          final String text;
          try {
            text = engineText(p);
          } finally {
            freeFn(p);
          }
          final got = recallLineIds(text);
          found.addAll(got);
          if (got.length < step) break;
          after = got.last;
        }
      } finally {
        calloc.free(k);
      }
      // the tag whose timeline names every record that can be in the set
      final first = keys.trim().split(RegExp(r'\s+')).first;
      final under = scope.isNotEmpty ? scope : (named > 0 ? first : '');
      final tagCounts = <int, int>{};
      if (under.isNotEmpty) {
        final u = under.toNativeUtf8();
        try {
          for (var before = 0;;) {
            final p = tl(h, u, before, step, nullptr, nullptr);
            if (p == nullptr) break;
            final String text;
            try {
              text = engineText(p);
            } finally {
              freeFn(p);
            }
            final rows = timelineTagCounts(text, syn);
            tagCounts.addAll(rows);
            if (rows.length < step) break;
            before = rows.keys.last; // the page's last row, as Recent pages on
          }
        } finally {
          calloc.free(u);
        }
      }
      return matchSet(found,
          tagCounts: under.isEmpty ? null : tagCounts,
          scoped: scope.isNotEmpty,
          named: named);
    });
  }

  /// Delete each record in [ids], off the UI isolate. Returns how many went.
  Future<int> delIdsAsync(List<int> ids) {
    final addr = _h.address;
    return Isolate.run(() {
      final lib = _load();
      final fn = lib.lookupFunction<_DelC, _DelD>('ais_embed_del');
      var n = 0;
      for (final id in ids) {
        if (fn(Pointer<Void>.fromAddress(addr), id) == 0) n++;
      }
      return n;
    });
  }

  /// Delete every record whose id is in [from, to), off the UI isolate: the
  /// undo of an import, whose ids are one contiguous run. Returns how many
  /// were deleted.
  Future<int> delRangeAsync(int from, int to) {
    final addr = _h.address;
    return Isolate.run(() {
      final lib = _load();
      final fn = lib.lookupFunction<_DelC, _DelD>('ais_embed_del');
      var n = 0;
      for (var id = from; id < to; id++) {
        if (fn(Pointer<Void>.fromAddress(addr), id) == 0) n++;
      }
      return n;
    });
  }

  /// One folder-sync pass over [folder] (a Syncthing / cloud folder): import every
  /// peer's framed bundle, then (re)write our own; heals a device-id clone.
  bool syncFolder(String folder) => syncFolderCode(folder) == 0;

  /// The same pass, keeping the engine's reason for a failure. 0 = synced; the
  /// negative codes are AIS_FOLDER_* (see c/sync.h) and each has its own remedy,
  /// so the UI must show WHICH. [force] accepts a folder we have synced with
  /// before that now holds no device copies at all.
  ///
  /// The forcing entry point is looked up lazily, in a try/catch: an older bundled
  /// libais.so does not export it, and an eager binding would take the class down
  /// at field initialisation instead of degrading to the plain call.
  int syncFolderCode(String folder, {bool force = false}) {
    final p = folder.toNativeUtf8();
    try {
      if (force) {
        try {
          final f = _lib.lookupFunction<_FoldC, _FoldD>('ais_embed_sync_folder_force');
          return f(_h, p, 1);
        } catch (_) {
          /* old engine: fall through to the plain pass */
        }
      }
      return _syncFolder(_h, p);
    } finally {
      calloc.free(p);
    }
  }

  /// A human sentence for a [syncFolderCode] result, or null when it succeeded.
  static String? syncFolderProblem(int code) {
    switch (code) {
      case 0:
        return null;
      case -2:
        return 'No such folder. Check the drive is plugged in.';
      case -3:
        return 'That path is a file, not a folder.';
      case -4:
        return 'That folder cannot be read. Check the drive and permissions.';
      case -5:
        return 'That folder holds no device copies at all, though we have synced '
            'with it before. The drive may not be mounted, or it was emptied or '
            'replaced.';
      case -6:
        return 'Merged what was there, but could not write into that folder: '
            'it may be read-only or full.';
      case -7:
        return 'Your notes were written there, but every other copy in that '
            'folder comes from a newer AIS. Update this app to receive them.';
      case -8:
        return 'Your notes were written there, but the other copies are '
            'damaged or half-written. If another device is writing now, try '
            'again in a moment.';
      default:
        return 'Folder sync failed.';
    }
  }

  /// Delete record [id]. True on success.
  bool del(int id) => _del(_h, id) == 0;

  /// Edit record [id]'s keys: a bare token attaches, a `-key` token detaches.
  /// True on success (false if id unknown/deleted).
  bool update(int id, String keys) {
    final k = keys.toNativeUtf8();
    try {
      return _update(_h, id, k) == 0;
    } finally {
      calloc.free(k);
    }
  }

  /// Replace record [id]'s value in place, preserving its id, save time and
  /// keys. [text] may span lines: the engine picks the representation at this
  /// write as saving does (multi-line to a fresh blob, one line inline).
  /// [oldValue] must be the record's exact stored value; for a document its
  /// `blobs/` path. Returns the engine code and, on success, the value the
  /// record now stores (the trimmed line or the fresh blob's path -- a record
  /// can hold several values, so nothing after the fact could tell which one
  /// this edit made). Codes: 0 success; -2 another record already holds the
  /// new value, -3 a deleted record still holds it until the next compaction,
  /// -1 a mismatch, an unknown id or an IO error. The store is left untouched
  /// on every failure.
  (int, String?) setValueText(int id, String oldValue, String text) {
    const outSz = 65536; // AIS_LINE_MAX: the longest line the engine stores inline
    Pointer<Utf8> o = nullptr, n = nullptr;
    final out = calloc<Uint8>(outSz).cast<Utf8>();
    try {
      o = oldValue.toNativeUtf8();
      n = text.toNativeUtf8();
      final rc = _setValueText(_h, id, o, n, out, outSz);
      return (rc, rc == 0 ? engineText(out) : null);
    } finally {
      if (o != nullptr) calloc.free(o);
      if (n != nullptr) calloc.free(n);
      calloc.free(out);
    }
  }

  /// [setValueText] for a locked note: [text] is sealed under [passphrase], which
  /// must open [oldValue] (-5 when it does not). Off the UI isolate, since it
  /// derives the key twice (~1s each); the caller holds other writes back.
  Future<(int, String?)> setValueLockedAsync(
      int id, String oldValue, String text, String passphrase) {
    final addr = _h.address;
    return Isolate.run(() {
      final fn = _load().lookupFunction<_SetValLockedC, _SetValLockedD>(
          'ais_embed_set_value_locked');
      const outSz = 8192; // AIS_SECRET_INLINE_BUF
      Pointer<Utf8> o = nullptr, n = nullptr, p = nullptr;
      final out = calloc<Uint8>(outSz).cast<Utf8>();
      try {
        o = oldValue.toNativeUtf8();
        n = text.toNativeUtf8();
        p = passphrase.toNativeUtf8();
        final rc = fn(Pointer<Void>.fromAddress(addr), id, o, n, p, out, outSz);
        return (rc, rc == 0 ? engineText(out) : null);
      } finally {
        if (o != nullptr) calloc.free(o);
        if (n != nullptr) _wipeFree(n);
        if (p != nullptr) _wipeFree(p);
        calloc.free(out);
      }
    });
  }

  /// The WHOLE document behind a `blobs/` [value], for the editor to start
  /// from ([display] is a bounded preview and may cut the tail). Null when
  /// [value] is not a document blob present on this device, or the engine
  /// refuses it for editing (binary / non-UTF-8 / oversized: doc.h's
  /// ais_embed_doc_read); the decode guard below is a belt on the same rule.
  String? docRead(String value) {
    Pointer<Utf8> v = nullptr, p = nullptr;
    try {
      v = value.toNativeUtf8();
      p = _docReadFn(_h, v);
      if (p == nullptr) return null;
      return p.toDartString();
    } on FormatException {
      return null;
    } finally {
      if (v != nullptr) calloc.free(v);
      if (p != nullptr) _free(p);
    }
  }

  void close() => _close(_h);
}
