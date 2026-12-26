// main.dart -- AIS native client. All logic is the C engine via AisEngine
// (ais_ffi.dart). The header is a translucent strip ABOVE the list, never an
// overlay, so the list stays visible.
import 'dart:async';
import 'dart:io';
import 'dart:ui';
import 'dart:math';
import 'package:flutter/foundation.dart' show defaultTargetPlatform;
import 'package:flutter/gestures.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:url_launcher/url_launcher.dart';
import 'package:file_selector/file_selector.dart';
import 'package:path_provider/path_provider.dart';
import 'package:qr_flutter/qr_flutter.dart';
import 'package:share_plus/share_plus.dart';
import 'package:speech_to_text/speech_to_text.dart';
import 'ais_ffi.dart';
import 'record_rows.dart';
import 'add_validation.dart';
import 'survival.dart';
import 'tag_sync.dart';
import 'foldermirror.dart';
import 'group_actions.dart';
import 'help.dart';
import 'version.dart';

void main() async {
  // Read the saved theme BEFORE the first frame: loading it afterwards paints one
  // frame of the wrong one, which is exactly the flash the setting exists to stop.
  WidgetsFlutterBinding.ensureInitialized();
  themeModeNotifier.value = await loadThemeMode();
  runApp(const AisApp());
}

// The theme choice, driven from the overflow menu via a ValueListenableBuilder and
// kept across launches in the app's own support dir -- NOT in the index: the index
// folder is what Syncthing carries between devices, and a screen preference set on
// the phone has no business changing the laptop's.
final ValueNotifier<ThemeMode> themeModeNotifier =
    ValueNotifier(ThemeMode.system);

Future<File> _themeFile() async =>
    File('${(await getApplicationSupportDirectory()).path}/theme');

/// The saved choice, or System when nothing is saved yet or the file is unreadable
/// (a fresh install, a cleared app dir): the app opens, it just opens as System.
Future<ThemeMode> loadThemeMode() async {
  try {
    final f = await _themeFile();
    if (!f.existsSync()) return ThemeMode.system;
    switch (f.readAsStringSync().trim()) {
      case 'light':
        return ThemeMode.light;
      case 'dark':
        return ThemeMode.dark;
      default:
        return ThemeMode.system;
    }
  } catch (_) {
    return ThemeMode.system;
  }
}

/// Best-effort: a theme that cannot be written is still applied for this session.
Future<void> saveThemeMode(ThemeMode m) async {
  try {
    final f = await _themeFile();
    f.parent.createSync(recursive: true);
    f.writeAsStringSync(m == ThemeMode.light
        ? 'light'
        : m == ThemeMode.dark
            ? 'dark'
            : 'system');
  } catch (e) {
    debugPrint('AIS: could not save the theme choice: $e');
  }
}

const kMonths = ['Jan','Feb','Mar','Apr','May','Jun','Jul','Aug','Sep','Oct','Nov','Dec'];

/// The Date chip's label for a "YYYY-MM-DD" range: "12\u201320 Aug" within a
/// month, "28 Jul \u2013 3 Aug" across months, the year added when it is not
/// this year's or the range spans two.
String dateRangeLabel(String from, String to, {DateTime? now}) {
  final a = DateTime.tryParse(from), b = DateTime.tryParse(to);
  if (a == null || b == null) return '$from \u2013 $to';
  final year = (now ?? DateTime.now()).year;
  String m(DateTime t) => kMonths[t.month - 1];
  if (a.year != b.year) {
    return '${a.day} ${m(a)} ${a.year} \u2013 ${b.day} ${m(b)} ${b.year}';
  }
  final y = a.year == year ? '' : ' ${a.year}';
  if (a.month != b.month) return '${a.day} ${m(a)} \u2013 ${b.day} ${m(b)}$y';
  if (a.day == b.day) return '${a.day} ${m(a)}$y';
  return '${a.day}\u2013${b.day} ${m(a)}$y';
}

/// [t] with letterSpacing 0 on every style.
TextTheme untrackedTextTheme(TextTheme t) {
  TextStyle? z(TextStyle? s) => s?.copyWith(letterSpacing: 0);
  return t.copyWith(
    displayLarge: z(t.displayLarge),
    displayMedium: z(t.displayMedium),
    displaySmall: z(t.displaySmall),
    headlineLarge: z(t.headlineLarge),
    headlineMedium: z(t.headlineMedium),
    headlineSmall: z(t.headlineSmall),
    titleLarge: z(t.titleLarge),
    titleMedium: z(t.titleMedium),
    titleSmall: z(t.titleSmall),
    bodyLarge: z(t.bodyLarge),
    bodyMedium: z(t.bodyMedium),
    bodySmall: z(t.bodySmall),
    labelLarge: z(t.labelLarge),
    labelMedium: z(t.labelMedium),
    labelSmall: z(t.labelSmall),
  );
}

class AisApp extends StatelessWidget {
  const AisApp({super.key});
  @override
  Widget build(BuildContext context) {
    // One seed, two schemes; every surface comes from the ColorScheme.
    const seed = Color(0xFF1A0DAB);
    ThemeData themed(Brightness b) {
      final t = ThemeData(
        useMaterial3: true,
        colorScheme: ColorScheme.fromSeed(seedColor: seed, brightness: b),
      );
      // San Francisco brings its own tracking; Roboto's letterSpacing on top
      // of it spreads iOS text out.
      return defaultTargetPlatform == TargetPlatform.iOS
          ? t.copyWith(textTheme: untrackedTextTheme(t.textTheme))
          : t;
    }

    return ValueListenableBuilder<ThemeMode>(
      valueListenable: themeModeNotifier,
      builder: (context, mode, _) => MaterialApp(
        title: 'AIS',
        debugShowCheckedModeBanner: false,
        theme: themed(Brightness.light),
        darkTheme: themed(Brightness.dark),
        themeMode: mode,
        home: const RecallPage(),
      ),
    );
  }
}

/// The local calendar day as "YYYY-MM-DD", what the engine's due rule takes.
String todayLocal() {
  final t = DateTime.now();
  return '${t.year.toString().padLeft(4, '0')}-'
      '${t.month.toString().padLeft(2, '0')}-${t.day.toString().padLeft(2, '0')}';
}

/// The elapsed due keys among [keys] (space-separated) on [today]: a `due:`
/// key whose date part is YYYY, YYYY-MM or YYYY-MM-DD and is not after the
/// day cut to that length. The engine's string rule (LAYOUT.md).
List<String> elapsedDueKeys(String keys, String today) => [
      for (final k in keys.split(RegExp(r'\s+')))
        if (k.startsWith('due:') &&
            RegExp(r'^\d{4}(-\d{2}(-\d{2})?)?$').hasMatch(k.substring(4)) &&
            k.substring(4).compareTo(today.substring(0, k.length - 4)) <= 0)
          k
    ];

/// A `due:` key whose date part is YYYY, YYYY-MM or YYYY-MM-DD: what the
/// calendar icon replaces. `due:soon` is a plain key.
bool isDueDateTag(String k) =>
    RegExp(r'^due:\d{4}(-\d{2}(-\d{2})?)?$').hasMatch(k);

/// [day] as the date part of the key the calendar icon writes, YYYY-MM-DD.
String dueDay(DateTime day) => '${day.year.toString().padLeft(4, '0')}-'
    '${day.month.toString().padLeft(2, '0')}-${day.day.toString().padLeft(2, '0')}';

/// The picker Later and the calendar icon share (GUI.md, "The due date
/// helper"): today first, 2000 to 2100. Null on Cancel.
Future<DateTime?> pickDueDay(BuildContext context) => showDatePicker(
      context: context,
      initialDate: DateTime.now(),
      firstDate: DateTime(2000),
      lastDate: DateTime(2100),
    );

/// The Add sheet's text rule: `due:[day]` replaces the first due:DATE token
/// of [tags] (later ones go), or is appended after a space. The rest of the
/// text, spacing included, stays as typed.
String withDueTag(String tags, String day) {
  final tag = 'due:$day';
  final token = RegExp(r'(^|[\s,])(due:\d{4}(-\d{2}(-\d{2})?)?)(?=[\s,]|$)');
  var seen = false;
  final out = tags.replaceAllMapped(token, (m) {
    if (seen) return '';
    seen = true;
    return '${m[1]}$tag';
  });
  if (seen) return out;
  if (tags.isEmpty || tags.endsWith(' ')) return '$tags$tag';
  return '$tags $tag';
}

/// The Edit tags rule: `due:[day]` takes the place of the first due:DATE chip
/// (later ones go), or joins the end of the list.
List<String> withDueChip(List<String> tags, String day) {
  final tag = 'due:$day';
  final at = tags.indexWhere(isDueDateTag);
  final kept = tags.where((t) => !isDueDateTag(t)).toList();
  return at < 0 ? [...kept, tag] : (kept..insert(at, tag));
}

/// What _listen needs from the microphone, so a widget test can fake a
/// session: the speech_to_text plugin on a phone (PluginVoice).
abstract class Voice {
  /// True when the recognizer is usable; the first call asks permission.
  Future<bool> init(
      {required void Function(String status) onStatus,
      required void Function(String error) onError});

  /// One session; each result says whether it is the final one.
  Future<void> listen(void Function(String words, bool isFinal) onResult);
  Future<void> stop();
  void cancel();
}

class PluginVoice implements Voice {
  final _s = SpeechToText();
  @override
  Future<bool> init(
          {required void Function(String status) onStatus,
          required void Function(String error) onError}) =>
      _s.initialize(onStatus: onStatus, onError: (e) => onError(e.errorMsg));

  // ON-DEVICE ONLY. The package default is onDevice: false, which streams the
  // audio to the platform's cloud recogniser, Google's on Android. A device
  // with no local recogniser gets no dictation and is told why.
  // A pause of 3 s, or 30 s in all, ends the session, so each tap transcribes
  // one phrase and the final result arrives without a stop.
  @override
  Future<void> listen(void Function(String words, bool isFinal) onResult) =>
      _s.listen(
        onResult: (r) => onResult(r.recognizedWords, r.finalResult),
        listenOptions: SpeechListenOptions(
            onDevice: true,
            pauseFor: const Duration(seconds: 3),
            listenFor: const Duration(seconds: 30)),
      );
  @override
  Future<void> stop() => _s.stop();
  @override
  void cancel() => _s.cancel();
}

/// The Scan or type a code dialog: the address and code, typed or scanned
/// (the prefill), or null on Cancel. Sync with no code says so and stays
/// open. Top-level so a widget test can pump it without the page.
///
/// [isFar] says whether an address is outside the private networks. When it
/// is, Sync first asks, with Cancel as the default: a link can carry any
/// address, and a join sends this device's items (all of them, or one tag's)
/// to the host it names.
///
/// [tag] makes it the code dialog of a tag sync: its title and its words name
/// the tag.
Future<(String, String)?> askJoinCode(BuildContext context,
    {String? prefillUrl,
    String? prefillToken,
    bool afterTimeout = false,
    bool Function(String url)? isFar,
    String? tag}) async {
  final scanned = prefillUrl != null && prefillToken != null;
  final urlCtrl = TextEditingController(text: prefillUrl ?? 'http://');
  final tokCtrl = TextEditingController(text: prefillToken ?? '');
  final go = await showDialog<bool>(
    context: context,
    builder: (ctx) {
      Future<void> sync() async {
        if (tokCtrl.text.trim().isEmpty) {
          ScaffoldMessenger.of(ctx).showSnackBar(const SnackBar(
              content: Text('Type the code shown on the other device')));
          return;
        }
        final url = urlCtrl.text.trim();
        if (isFar != null && isFar(url)) {
          final anyway = await askFarAddress(ctx, url, tag: tag);
          if (!anyway || !ctx.mounted) return;
        }
        Navigator.pop(ctx, true);
      }

      return _OwnedFields(
        owned: [urlCtrl, tokCtrl],
        child: AlertDialog(
          scrollable: true,
          title: Text(tag == null ? 'Scan or type a code' : 'Type the code for $tag'),
          content: Column(
            mainAxisSize: MainAxisSize.min,
            children: [
              TextField(
                controller: urlCtrl,
                autofocus: !scanned, // don't pop the keyboard when it's already filled
                autocorrect: false,
                enableSuggestions: false,
                keyboardType: TextInputType.url,
                decoration: const InputDecoration(
                    labelText: 'Address',
                    hintText: 'http://192.168.1.5:8766',
                    helperText: 'As shown under the code on the other device'),
              ),
              TextField(
                controller: tokCtrl,
                onSubmitted: (_) => sync(), // Enter = Sync
                autocorrect: false,
                enableSuggestions: false,
                decoration: const InputDecoration(labelText: 'Code'),
              ),
              const SizedBox(height: 8),
              Text(
                  afterTimeout
                      ? 'It did not answer in time. If iOS just asked to allow '
                          'local network access, tap Sync again.'
                      : scanned
                          ? 'Scanned from the other device. Tap Sync to connect.'
                          : tag != null
                              ? 'On the other device, choose Sync one tag, type $tag '
                                  'and Show a code. Type its address and code here.'
                              : "These come from the OTHER device: open AIS there, tap "
                                  "Sync & backup, choose Show a code, and it shows both. "
                                  "Scanning it with your camera fills them in for you.",
                  style: Theme.of(ctx).textTheme.bodySmall),
            ],
          ),
          actions: [
            TextButton(
                onPressed: () => Navigator.pop(ctx, false),
                child: const Text('Cancel')),
            FilledButton(onPressed: sync, child: const Text('Sync')),
          ],
        ),
      );
    },
  );
  // Read the fields now; _OwnedFields frees the controllers with the route.
  final url = urlCtrl.text.trim();
  final token = tokCtrl.text.trim();
  return go == true ? (url, token) : null;
}

/// The question before a join to an address outside the private networks:
/// true on Sync anyway. Cancel, on the left, is the default, as in askTagJoin.
Future<bool> askFarAddress(BuildContext context, String url, {String? tag}) async =>
    await showDialog<bool>(
      context: context,
      builder: (c) => AlertDialog(
        title: const Text('Not on your network'),
        content: Text(tag == null
            ? '$url is not an address on a home or office '
                'network. Syncing sends everything you saved to that computer.'
            : '$url is not an address on a home or office '
                'network. Syncing sends your items tagged $tag to that computer.'),
        actions: [
          FilledButton(
              autofocus: true,
              onPressed: () => Navigator.pop(c, false),
              child: const Text('Cancel')),
          TextButton(
              onPressed: () => Navigator.pop(c, true),
              child: const Text('Sync anyway')),
        ],
      ),
    ) ==
    true;

/// The Sync & backup sheet's nearby-device rows, in order: Show a code, Scan
/// or type a code, Sync one tag, Get AIS on the other device. [pick] gets
/// 'host', 'join', 'tag' or 'get'.
List<Widget> nearbySyncRows(void Function(String choice) pick) => [
      ListTile(
        leading: const Icon(Icons.wifi_tethering),
        title: const Text('Show a code'),
        subtitle: const Text('Start here. The other device scans it.'),
        onTap: () => pick('host'),
      ),
      ListTile(
        leading: const Icon(Icons.qr_code_scanner),
        title: const Text('Scan or type a code'),
        subtitle: const Text('Use this on the second device'),
        onTap: () => pick('join'),
      ),
      ListTile(
        leading: const Icon(Icons.label_outline),
        title: const Text('Sync one tag'),
        subtitle: const Text('Only the items under one tag, with another device'),
        onTap: () => pick('tag'),
      ),
      ListTile(
        leading: const Icon(Icons.install_mobile),
        title: const Text('Get AIS on the other device'),
        subtitle: const Text('No AIS there yet? A code for the download page.'),
        onTap: () => pick('get'),
      ),
    ];

class RecallPage extends StatefulWidget {
  // Test seam for the microphone. Null = the plugin.
  final Voice? voice;
  // Test seam for the tag-suggestion rows: `flutter test` runs with no engine
  // (CI builds no libais.so), so the lookup is injectable. Null = the engine's
  // engine's prefix lookup (_tagMatches).
  final List<String> Function(String prefix)? tagLookup;
  // Same seam for the search path: recall and find are injectable so the
  // search tests run engine-less too. Null = the real engine.
  final List<Hit> Function(String keys, bool orMode)? recallLookup;
  final List<Hit> Function(String needle)? findLookup;
  // Same seam for the Tags view: the whole tag cloud, busiest first.
  final List<TagRow> Function()? tagCloud;
  // Same seam for Recent: page one, under the project tag ('' = all).
  final List<TlRow> Function(String key)? timelineLookup;
  // Same seam for the Due group: the rows under an elapsed due key.
  final List<TlRow> Function()? dueLookup;
  // Same seam for a key edit (Done, Later): true when the engine took it.
  final bool Function(int id, String keys)? updateHook;
  // Same seams for a locked note and a text edit: the plain text or null for a
  // wrong password; the engine's code and the value now stored ([pass] is null
  // for a note that is not locked).
  final Future<String?> Function(String value, String pass)? revealHook;
  final Future<(int, String?)> Function(
      int id, String oldValue, String text, String? pass)? saveTextHook;
  // Same seam for the uninstall-survival flow (survival.dart): a fake mobile
  // store the tests save into and restore from. Null = the real engine.
  final SurvivalHarness? survival;
  // Same seam for a tag sync's counts: (records, locked), null for a tag no
  // sync takes. Null = the engine's ais_embed_tag_count.
  final (int, int)? Function(String tag)? tagCount;
  // Same seam for the tag sync itself, hosting (url null) or joining. Null =
  // the engine's syncTagAsync. With it set the sync routes run engine-less.
  final Future<TagSyncResult> Function(String tag, String token,
      {String? url, int port})? syncTag;
  // Same seam for Remove tag: how many items lost the tag, -1 on error. Null =
  // the engine's ais_embed_untag.
  final int Function(String tag)? untagHook;
  // Same seam for Rename tag: how many items were renamed, -1 on error.
  final int Function(String tag, String to)? renameHook;
  // Same seams for Synonyms: the engine's lines, and a change (OTHER null takes
  // TAG out of its group) with the engine's code.
  final String Function()? synonymsLookup;
  final int Function(String tag, String? other)? synonymHook;
  // Same seams for Delete all these items: every id a search matches with how
  // many of them carry other tags, and the delete of a set (how many went).
  final (List<int>, int) Function(String sent, bool any)? matchIds;
  final int Function(List<int> ids)? deleteIdsHook;
  // Same seam for the off-network test of an address. Null = AisIndex.urlIsFar.
  final bool Function(String url)? urlIsFar;
  const RecallPage(
      {super.key,
      this.voice,
      this.tagLookup,
      this.recallLookup,
      this.findLookup,
      this.tagCloud,
      this.timelineLookup,
      this.dueLookup,
      this.updateHook,
      this.revealHook,
      this.saveTextHook,
      this.survival,
      this.tagCount,
      this.syncTag,
      this.untagHook,
      this.renameHook,
      this.synonymsLookup,
      this.synonymHook,
      this.matchIds,
      this.deleteIdsHook,
      this.urlIsFar});
  @override
  State<RecallPage> createState() => _RecallPageState();
}

class _RecallPageState extends State<RecallPage> with WidgetsBindingObserver {
  final _q = TextEditingController();
  final _qFocus = FocusNode(); // so a suggestion tap can hand focus back
  late final Voice _speech = widget.voice ?? PluginVoice();
  bool _listening = false; // a session is open: the mic shows it
  // Live search: each keystroke reschedules this, _recall() fires on the pause.
  Timer? _debounce;
  AisEngine? _ais;
  List<Hit> _results = const [];
  // id -> how many FURTHER links that record holds beyond the one shown.
  Map<int, int> _resultExtra = const {};
  // Tags for the current recall/find results, keyed by record id. The recall Hit
  // carries only id+value, so tags are fetched ONCE when results load (here, not
  // in the itemBuilder, which reruns on scroll). Cleared whenever results reset.
  Map<int, String> _resultKeys = const {};
  // Ids in _results that matched the query only in their VALUE (via find()),
  // not by tag. They sit at the tail of _results, rendered under one
  // "Found in the text" separator. Empty = no value section.
  Set<int> _valueOnly = const {};
  List<TlRow> _tl = const [];
  // The Due group at the top of Recent (GUI.md): loaded with the timeline,
  // whatever the project and the date range. Five rows show unless expanded.
  List<TlRow> _due = const [];
  bool _dueAll = false;
  static const int _dueShow = 5;
  List<TagRow> _tags = const [];
  int _tlBefore = 0; // cursor: the id of the last row of the loaded timeline page
  bool _tlMore = false; // last page was full, so more may exist
  String _tlFrom = ''; // timeline date range, "YYYY-MM-DD" ('' = open)
  String _tlTo = '';
  static const int _tlPage = 100;
  // Recall is keyset-paged: the cursor is the largest id shown (recall emits
  // ascending). find() is unpaged.
  static const int _recallPage = 100;
  int _recallBefore = 0;
  bool _recallMore = false;
  // Tags: the whole cloud is fetched once per load into _tagsAll (one engine
  // scan) and _tags shows it _tagsPage rows at a time.
  static const int _tagsPage = 100;
  List<TagRow> _tagsAll = const [];
  bool _tagsMore = false;
  // Multi-tag search mode: false = AND (under EVERY tag), true = OR (under ANY).
  bool _matchAny = false;
  String _view = 'timeline'; // recall | timeline | tags -- open on content, not a blank search
  // Ids optimistically removed from the lists but not yet committed to the
  // engine: they sit in their Undo window. A commit clears the id and calls del().
  final Set<int> _pendingDelete = {};
  // One per pending delete: the Undo window measured in TIME. The snackbar's
  // closed future was the only trigger before, and it does not fire reliably.
  final Map<int, Timer> _delTimers = {};
  // The live "Deleted / UNDO" snackbar per pending id: once del() has run, UNDO
  // would fake-restore a row the engine no longer holds, so a commit dismisses it.
  final Map<int, ScaffoldFeatureController<SnackBar, SnackBarClosedReason>>
      _delSnack = {};
  // Done on a due row: the same deferred commit as a delete. The pending edit
  // is the "-due:X" tokens to send when the Undo window lapses.
  final Map<int, String> _pendingDone = {};
  // An action on a whole set (Remove tag, Rename tag, Delete all these items)
  // inside its Undo window: _pendingGroup until it is sent to the engine,
  // _groupFace until the engine has answered, so its rows stay as shown.
  _GroupOp? _pendingGroup;
  _GroupOp? _groupFace;
  Timer? _groupTimer;
  ScaffoldFeatureController<SnackBar, SnackBarClosedReason>? _groupSnack;
  bool _hiddenId(int id) =>
      _pendingDelete.contains(id) || (_groupFace?.ids.contains(id) ?? false);
  final Map<int, Timer> _doneTimers = {};
  final Map<int, ScaffoldFeatureController<SnackBar, SnackBarClosedReason>>
      _doneSnack = {};
  bool _voice = false;
  bool _searched = false;
  // Full-text mode: set when the user taps "Search note text instead" on the
  // empty state. Every key search already appends note-text matches (_recall's
  // value half); this re-runs find() alone on the normalized query. Reset on any
  // new key search, clear, or view change.
  bool _textSearch = false;
  String _status = 'Loading…';
  bool _openFailed = false; // the engine refused the index: show it, offer Retry
  String _query = '';
  String _dir = '';
  // The project: one tag the app keeps active (doc/dev/project-chip/SPEC.md).
  // Recent lists only its items, a search is ANDed with it, the Add sheet
  // starts with it; the engine sees an ordinary tag. Kept per library in the
  // sidecar <dir>_project, beside _lastsync.
  String _project = '';
  Synonyms _syn = const {}; // read again with every list a view loads
  bool _projectSaid = false; // engine-less stand-in for the <dir>_project_said flag
  bool _searchAll = false;   // the next search runs over all items, once
  String _resultScope = '';  // the project the shown results were searched in
  String _querySent = '';    // the keys the engine was asked, project included
  // One sync at a time: a scanned deep link arrives off the platform channel, not
  // through the barrier dialog, so it could otherwise start a second sync on the
  // shared engine handle mid-sync (data race). This gates every sync entry point.
  bool _syncBusy = false;
  // Folder auto-sync (a Syncthing / cloud folder). Path remembered per-index in
  // <dir>/syncfolder. A pass runs on open, after a save/delete, and on "Sync now":
  // no background polling. Empty = off. On Android it is a content:// tree the
  // engine cannot opendir(), so a pass mirrors it into <dir>/foldmirror first
  // (foldermirror.dart, MainActivity's mirrorTreeIn) and streams our own bundle
  // back with exportToTree.
  String _syncFolder = '';
  String _syncFolderSaid = '';   // the last folder-sync problem reported, to not repeat it
  bool _folderPassBusy = false;  // a mirror pass awaits the platform; one at a time
  bool _folderPassAgain = false; // a pass asked for while one ran: run once more after

  // Uninstall survival (Android): a SAF folder the user picked; a bundle copy
  // of the whole index is kept there so it outlives the app. The tree URI is
  // remembered per-index in <dir>/backuptree; '' = off. The C engine cannot
  // POSIX-open SAF trees, so the copy moves over the ais/backup channel
  // (MainActivity streams it in and out).
  String _backupTree = '';
  bool _backupSaid = false;  // a failed refresh is reported once per session
  bool _backupDirty = false; // the index changed since the last copy refresh
  String _restoreProblem = ''; // shown inside the empty state, its own style

  // When this device last synced by ANY route, so the Sync sheet can say so.
  // Kept BESIDE the index, not inside it, so it stays this device's own answer:
  // a peer's copy of the file would report a sync this device never made.
  DateTime? _lastSync;

  // Custom-scheme deep links (ais://sync?... and ais://tag?...). The native side (MainActivity /
  // AppDelegate) pushes live links as 'onLink' and holds a cold-start link for
  // 'getInitialLink'. Absent on desktop, where the calls just throw and are ignored.
  static const _linkChannel = MethodChannel('ais/deeplink');

  // Android share-sheet intake (ACTION_SEND, text/plain). MainActivity holds a
  // share that cold-started the app for 'getInitialShared' and pushes one that
  // arrives while running as 'onShared'; either way the text prefills the Add
  // sheet. Absent on desktop and iOS, where the calls just throw and are ignored.
  static const _shareChannel = MethodChannel('ais/share');

  // iOS: set NSURLIsExcludedFromBackupKey on the index dir (AppDelegate.swift).
  // Android: the SAF keep-a-copy folder (pickBackupTree / exportToTree /
  // importFromTree, see MainActivity.kt). On desktop the calls just throw.
  static const _backupChannel = MethodChannel('ais/backup');

  // Hosting shows a QR and waits up to five minutes for the other device to scan
  // it -- far longer than a phone's screen timeout, so the code would go dark
  // mid-scan. Held only while the host dialog is up.
  static const _screenChannel = MethodChannel('ais/screen');

  Future<void> _keepAwake(bool on) async {
    try {
      await _screenChannel.invokeMethod<bool>('keepAwake', on);
    } catch (_) {
      // desktop, or an older bundle with no handler: the screen behaves normally
    }
  }

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);   // to commit a pending delete on the way out
    _init();
  }

  // A delete armed inside its Undo window has not reached the engine yet. If the
  // app goes away first, the row comes back on the next launch and reads as "I
  // deleted it and it came back". Leaving the foreground is the user finishing
  // with the screen, so it settles the delete: Undo's window is the seconds they
  // are LOOKING at the snackbar, not the rest of the process's life.
  @override
  void didChangeAppLifecycleState(AppLifecycleState state) {
    if (state == AppLifecycleState.paused ||
        state == AppLifecycleState.hidden ||
        state == AppLifecycleState.detached) {
      _flushPendingDeletes();
      // Leaving the foreground is also the last safe moment to refresh the
      // survival copy: an uninstall can follow without the app running again.
      if (_backupDirty) _refreshBackupCopy();
    }
  }

  // Mobile behaviors (the survival hint, the empty-state restore) under test:
  // the harness stands in for the phone, since `flutter test` runs on the host.
  bool get _mobile =>
      widget.survival != null || Platform.isAndroid || Platform.isIOS;

  // Desktop shares the index the CLI resolves (nearest .ais/, ~/.ais/config, else
  // ~/.ais) through the engine, so no env vars. Mobile uses the app's private dir.
  Future<String> _indexDir() async {
    if (Platform.isAndroid || Platform.isIOS) {
      final docs = await getApplicationDocumentsDirectory();
      return '${docs.path}/ais';
    }
    final dir = AisIndex.locate();
    if (dir == null || dir.isEmpty) {
      throw Exception('cannot resolve the default index');
    }
    return dir;
  }

  // iOS backs Documents/ up to iCloud BY DEFAULT, so the index is uploaded unless
  // opted out with NSURLIsExcludedFromBackupKey -- a native-only flag, hence the
  // channel. Must run AFTER the directory exists and on every launch: it does not
  // survive the dir being recreated. Failure is logged, not swallowed.
  Future<void> _excludeFromICloud(String dir) async {
    if (!Platform.isIOS) return;
    try {
      final ok = await _backupChannel.invokeMethod<bool>('excludeFromBackup', dir);
      if (ok != true) debugPrint('AIS: could not exclude $dir from iCloud backup');
    } catch (e) {
      debugPrint('AIS: iCloud backup exclusion unavailable: $e');
    }
  }

  Future<void> _init() async {
    // The harness IS the store: no engine, no channels (see survival.dart).
    final h = widget.survival;
    if (h != null) {
      _dir = h.dir;
      _project = _loadProject();
      _status = 'Type tags, then Search. Tap Add to save.';
      _loadTimeline();
      if (mounted) setState(() {});
      return;
    }
    if (widget.timelineLookup != null) {
      _loadTimeline(); // the Recent seam stands in for the engine's page
      if (mounted) setState(() {});
      _wireDeepLinks(); // a test's link reaches the sync seams
      return;
    }
    try {
      final dir = await _indexDir();
      Directory(dir).createSync(recursive: true);
      await _excludeFromICloud(dir);
      _ais = AisEngine(dir);
      _dir = dir;
      _openFailed = false;
      _status = 'Type tags, then Search. Tap Add to save.';
      _syncFolder = _loadSyncFolder();
      _backupTree = _loadBackupTree();
      _loadLastSync();
      _project = _loadProject();
      _loadTimeline(); // open showing recent items, not a blank search pane
      _runFolderSync(silent: true); // pull peer changes on open (opening is the user action)
    } catch (e) {
      // The engine reports every refusal as "cannot open", and the likeliest
      // cause is a shared folder (Syncthing) a newer AIS has upgraded: it
      // refuses that rather than resolve deletes the old way. Say both.
      _openFailed = true;
      _status = 'Couldn’t open your notes.\n$e\n'
          'If a newer AIS saved them, they are safe and unchanged: update this app.';
    }
    // Speech initializes on the first mic tap (see _listen), tying the permission
    // prompt to a user gesture rather than app launch.
    if (mounted) setState(() {});
    _wireDeepLinks();
    _wireShareIntake();
  }


  // Register the live-link handler, then check for a link that cold-started us.
  void _wireDeepLinks() {
    _linkChannel.setMethodCallHandler((call) async {
      if (call.method == 'onLink' && call.arguments is String) {
        await _handleLink(call.arguments as String);
      }
    });
    _linkChannel.invokeMethod<String>('getInitialLink').then((link) {
      if (link != null && link.isNotEmpty) _handleLink(link);
    }).catchError((_) {}); // no such channel on desktop; ignore
  }

  // Register the live-share handler, then check for a share that cold-started us.
  void _wireShareIntake() {
    _shareChannel.setMethodCallHandler((call) async {
      if (call.method == 'onShared' && call.arguments is String) {
        _handleShared(call.arguments as String);
      }
    });
    _shareChannel.invokeMethod<String>('getInitialShared').then((text) {
      if (text != null && text.isNotEmpty) _handleShared(text);
    }).catchError((_) {}); // no such channel on desktop; ignore
  }

  // Text shared from another app prefills the Add sheet's value. Tags stay the
  // user's: a share's subject line is dropped on the native side, never turned
  // into tags here.
  Future<void> _handleShared(String text) async {
    if (!mounted || text.isEmpty) return;
    // A share can arrive over an open sheet or dialog; clear the way first,
    // like a scanned link does.
    if (!await _clearWay()) return;
    _showAdd(value: text);
  }

  // Close every sheet, dialog and page above the list, for a link or a share,
  // asking first about typed text: popUntil passes a route's own PopScope by.
  Future<bool> _clearWay() async {
    for (final unsaved in [..._drafts]) {
      if (await unsaved() && !(mounted && await _confirmDiscard(context))) return false;
    }
    if (!mounted) return false;
    Navigator.of(context).popUntil((r) => r.isFirst);
    return true;
  }

  // A scanned ais://sync?host=IP:PORT&token=HEX link, or an ais://tag link
  // (_handleTagLink), opened by the phone's own camera and routed here by the OS. Confirm before joining: a link can come from
  // anywhere and a sync shares this device's records.
  Future<void> _handleLink(String link) async {
    if (!_canSync || !mounted) return;
    // Say so when a link is unusable. The app is already in the foreground by the
    // time this runs (the OS routed the link here), so returning in silence looks
    // exactly like the app opening and doing nothing. A camera app that mangles
    // the query, or a half-copied link, lands here.
    void bad() {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(const SnackBar(
            content: Text('That pairing link is incomplete. Ask the other device '
                'to show it again, or type the address and code yourself.')));
      }
    }

    final Uri uri;
    try {
      uri = Uri.parse(link);
    } catch (_) {
      bad();
      return;
    }
    if (uri.scheme == 'ais' && uri.host == 'tag') {
      await _handleTagLink(link, bad);
      return;
    }
    if (uri.scheme != 'ais' || uri.host != 'sync') return;   // not ours: not our business
    final host = uri.queryParameters['host'] ?? '';
    final token = uri.queryParameters['token'] ?? '';
    if (host.isEmpty || token.isEmpty) {
      bad();
      return;
    }
    if (_syncBusy) {
      ScaffoldMessenger.of(context).showSnackBar(const SnackBar(
          content: Text('A sync is already running. Finish it first.')));
      return;
    }
    // The scan can arrive while a sheet/dialog is already open, so dismiss it
    // before opening Join with the scanned host + token FILLED IN to confirm.
    if (!await _clearWay()) return;
    await _syncJoin(prefillUrl: 'http://$host', prefillToken: token);
  }

  // Engine calls behind the test seams: with no libais.so the widget tests
  // inject recall/find, so the whole search path runs engine-less (keys then
  // just come back empty).
  List<Hit> _recallHits(String keys) =>
      widget.recallLookup?.call(keys, _matchAny) ??
      _ais!.recallPage(keys, orMode: _matchAny, after: 0, count: _recallPage);
  List<Hit> _findHits(String needle) =>
      widget.findLookup?.call(needle) ?? _ais?.find(needle) ?? const [];
  // The tags of the rows a search is about to show, read in one engine pass
  // (keysOfMany) and kept for that one search: each row asked the engine twice
  // before, once for the project filter and once for its tag line.
  Map<int, String> _keysPage = const {};
  void _primeKeys(Iterable<int> ids) {
    final e = _ais;
    Map<int, String> got = const {};
    if (e != null) {
      try {
        got = e.keysOfMany(ids);
      } catch (_) {
        got = const {}; // each row asks for itself, as before
      }
    }
    _keysPage = got;
  }

  String _keysFor(int id) => (_keysPage[id] ?? _ais?.keysOf(id) ?? '').trim();

  void _recall() {
    final keys = _normKeys(_q.text);
    if ((_ais == null && widget.recallLookup == null) || keys.isEmpty) return;
    // Page one only. The cursor/more come from the RAW page, so the Undo-window
    // filter below cannot make the page look short and stop pagination early.
    // Inside a project the AND query carries the project; an OR query keeps the
    // typed tags ORed and drops the rows not filed under it. "Search all items"
    // lifts the project for one search.
    final scope = _searchAll ? '' : _project;
    _searchAll = false;
    final sent = scope.isEmpty || _matchAny ? keys : '$scope $keys';
    _loadSyn();
    final page = _recallHits(sent);
    final found = _findHits(_q.text.trim());
    _primeKeys([for (final h in page) h.id, for (final h in found) h.id]);
    // Exclude ids still inside their Undo window: a re-query must not resurrect
    // a row the user just deleted.
    final g = oneRowPerRecord(page
        .where((h) =>
            !_hiddenId(h.id) &&
            (scope.isEmpty || !_matchAny || _filedUnder(h.id, scope)))
        .toList());
    final r = g.rows;
    // The VALUE half: the engine's substring find() over note values, appended
    // after the tag matches under one separator. A record the tag half already
    // lists is not repeated. The OR chip means nothing here: find takes no keys;
    // the project does, through the rows' tags.
    final tagIds = {for (final h in page) h.id};
    final gv = oneRowPerRecord(found
        .where((h) =>
            !_hiddenId(h.id) &&
            !tagIds.contains(h.id) &&
            (scope.isEmpty || _filedUnder(h.id, scope)))
        .toList());
    final v = gv.rows;
    final keysMap = {for (final h in [...r, ...v]) h.id: _keysFor(h.id)};
    _keysPage = const {}; // an edit after this search must be read afresh
    setState(() {
      _query = keys;
      _querySent = sent;
      _resultScope = scope;
      _searched = true;
      _textSearch = false; // a fresh key search leaves the text-fallback mode
      _resultExtra = {...g.extra, ...gv.extra};
      _results = [...r, ...v];
      _valueOnly = {for (final h in v) h.id};
      _resultKeys = keysMap;
      _recallBefore = page.isNotEmpty ? page.last.id : 0;
      _recallMore = page.length == _recallPage;
    });
  }

  // Flip AND/OR match mode and re-run the current key search from page one.
  void _setMatchAny(bool v) {
    setState(() => _matchAny = v);
    if (_view == 'recall' && !_textSearch && _q.text.trim().isNotEmpty) _recall();
  }

  // Page on with the recall cursor. No-op for the find() text fallback (unpaged)
  // and when the last page was short.
  void _loadMoreRecall() {
    if (_ais == null || !_recallMore || _textSearch || _query.isEmpty) return;
    final page = _ais!.recallPage(_querySent, orMode: _matchAny, after: _recallBefore, count: _recallPage);
    _primeKeys([for (final h in page) h.id]);
    final gm = oneRowPerRecord(page
        .where((h) =>
            !_hiddenId(h.id) &&
            (_resultScope.isEmpty || !_matchAny || _filedUnder(h.id, _resultScope)))
        .toList());
    final fresh = gm.rows;
    final extra = gm.extra;
    final keysMap = {for (final h in fresh) h.id: _keysFor(h.id)};
    _keysPage = const {};
    setState(() {
      // New tag rows go BEFORE the value section, and a value row this page
      // proves is really a tag match is promoted (its value copy dropped).
      final freshIds = {for (final h in fresh) h.id};
      final tagRows = _results.where((h) => !_valueOnly.contains(h.id));
      final valRows = _results
          .where((h) => _valueOnly.contains(h.id) && !freshIds.contains(h.id));
      _valueOnly = _valueOnly.difference(freshIds);
      _results = [...tagRows, ...fresh, ...valRows];
      _resultKeys = {..._resultKeys, ...keysMap};
      _resultExtra = {..._resultExtra, ...extra};
      if (page.isNotEmpty) _recallBefore = page.last.id;
      _recallMore = page.length == _recallPage;
    });
  }

  // Live/submitted search from the persistent header field. That field shows on
  // every tab, so typing must bring the recall view forward: otherwise _recall()
  // fills _results while the body still shows the timeline.
  void _recallLive() {
    if (_view == 'recall') {
      _recall();
    } else {
      _setView('recall'); // flushes pending deletes, then _recall() (query non-empty)
    }
  }

  // The SECONDARY full-text fallback, over note VALUES via find(). Reached ONLY by
  // an explicit tap on "Search note text instead" -- never on typing, debounce,
  // submit, or view change.
  void _findText() {
    if (_ais == null || _query.isEmpty) return;
    final all = _ais!.find(_query);
    _primeKeys([for (final h in all) h.id]);
    final r = all
        .where((h) =>
            !_hiddenId(h.id) &&
            (_resultScope.isEmpty || _filedUnder(h.id, _resultScope)))
        .toList();
    final keysMap = {for (final h in r) h.id: _keysFor(h.id)};
    _keysPage = const {};
    setState(() {
      _searched = true;
      _textSearch = true;
      _results = r;
      _valueOnly = const {}; // one flat list here, no separator
      _resultKeys = keysMap;
      _recallMore = false; // find() returns the whole set: nothing to page
    });
  }

  void _setView(String v) {
    _flushPendingDeletes(); // commit pending deletes so a re-query can't resurrect them
    setState(() {
      _view = v;
      _textSearch = false; // leaving/returning to a view drops the text fallback
      _resultKeys = const {}; // stale on any view change; _recall repopulates
      _notHereCache.clear(); // re-check file presence after a reload (a sync may have landed a blob)
    });
    if (v == 'recall') {
      if (_q.text.trim().isNotEmpty) {
        _recall();
      } else {
        // empty query: blank the pane and show the hint, like the other GUIs
        setState(() {
          _results = const [];
          _valueOnly = const {};
          _searched = false;
          _recallMore = false;
          _status = _searchHint;
        });
      }
    } else if (v == 'timeline') {
      _loadTimeline();
    } else {
      _loadTags();
    }
  }

  void _loadSyn() {
    _syn = synonymLines(widget.synonymsLookup?.call() ?? _ais?.synonyms() ?? '');
    _tagFilter = null;
  }

  // Fresh tag-cloud load: the whole cloud in one engine call, the first page
  // shown, and the typed filter reset: text left in the field by an earlier
  // search is a query, not a filter on the cloud.

  void _loadTags() {
    _loadSyn();
    _tagFilter = null;
    _tagsTyped = '';
    final all = widget.tagCloud?.call() ?? _ais?.tags() ?? const <TagRow>[];
    setState(() {
      _tagsAll = all;
      _tags = all.take(_tagsPage).toList();
      _tagsMore = all.length > _tags.length;
    });
  }

  // Show the next _tagsPage rows of the loaded cloud; no engine call.
  void _loadMoreTags() {
    if (!_tagsMore) return;
    setState(() {
      _tags = _tagsAll.take(_tags.length + _tagsPage).toList();
      _tagsMore = _tagsAll.length > _tags.length;
    });
  }

  // Existing tags starting with [prefix] (case-insensitive), busiest first, at
  // most six: what the TagSuggestRow under every tag field shows. One engine
  // call that reads only the prefix's shard, so it costs by the keys sharing
  // the prefix, not by the size of the cloud. Widget tests inject
  // widget.tagLookup instead: they run with no engine.
  List<String> _tagMatches(String prefix) {
    final injected = widget.tagLookup;
    if (injected != null) return injected(prefix);
    final e = _ais;
    if (e == null || prefix.isEmpty) return const [];
    return e.tagsPrefix(prefix, count: 6).map((t) => t.key).toList();
  }

  // Fresh timeline load: page one from the newest, within [_tlFrom, _tlTo].
  void _loadTimeline() {
    _loadSyn();
    final page = widget.timelineLookup?.call(_project) ??
        widget.survival
            ?.timeline()
            .where((r) => _project.isEmpty || _filedUnderKeys(r.keys, _project))
            .toList() ??
        _ais?.timeline(before: 0, count: _tlPage, from: _tlFrom, to: _tlTo, key: _project) ??
        const [];
    // The engine keeps no empty tag: Recent inside a project, with no date
    // range, coming back empty means its last item went, and the project ends.
    if (page.isEmpty &&
        _project.isNotEmpty &&
        _tlFrom.isEmpty &&
        _tlTo.isEmpty &&
        (_ais != null || widget.survival != null || widget.timelineLookup != null)) {
      _endProject();
      _loadTimeline();
      return;
    }
    final due = widget.dueLookup?.call() ??
        _ais?.due(today: todayLocal()) ??
        const <TlRow>[];
    setState(() {
      // Hide ids inside their Undo window; cursor/more come from the raw page.
      _tl = page.where((r) => !_hiddenId(r.id)).toList();
      _tlBefore = page.isNotEmpty ? page.last.id : 0;
      _tlMore = page.length == _tlPage;
      _due = due
          .where((r) =>
              !_hiddenId(r.id) && !_pendingDone.containsKey(r.id))
          .toList();
    });
  }

  Future<void> _pickRange() async {
    final r = await showDateRangePicker(
      context: context,
      firstDate: DateTime(2000),
      lastDate: DateTime(2100),
      initialDateRange: (_tlFrom.isNotEmpty && _tlTo.isNotEmpty)
          ? DateTimeRange(
              start: DateTime.tryParse(_tlFrom) ?? DateTime.now(),
              end: DateTime.tryParse(_tlTo) ?? DateTime.now())
          : null,
    );
    if (r == null) return;
    String d(DateTime t) => '${t.year.toString().padLeft(4, '0')}-'
        '${t.month.toString().padLeft(2, '0')}-${t.day.toString().padLeft(2, '0')}';
    _tlFrom = d(r.start);
    _tlTo = d(r.end);
    _loadTimeline();
  }

  void _clearRange() {
    if (_tlFrom.isEmpty && _tlTo.isEmpty) return;
    _tlFrom = '';
    _tlTo = '';
    _loadTimeline();
  }

  static const _months = kMonths;
  String _fmtDay(String d) {
    final p = d.split('-');
    if (p.length < 3) return d;
    return '${int.parse(p[2])} ${_months[int.parse(p[1]) - 1]} ${p[0]}';
  }

  Future<void> _listen() async {
    // A tap while listening ends the session. iOS keeps one open until it is
    // stopped and reports the transcript since it began, so without a stop the
    // next phrase lands after the earlier ones, even in a field cleared between.
    if (_listening) {
      await _speech.stop();
      if (mounted) setState(() => _listening = false);
      return;
    }
    // First tap: init the recognizer, which triggers the runtime mic-permission
    // prompt on Android/iOS. _voice stays false on desktop or if denied.
    if (!_voice) {
      try {
        // onError carries the case that matters most: a device with no OFFLINE
        // language model refuses an on-device session rather than falling back to
        // the cloud, and with no listener that arrives as silence.
        _voice = await _speech.init(
            // The recognizer ended on its own: a pause, the limit, an error.
            onStatus: (st) {
              if (mounted && st != 'listening') {
                setState(() => _listening = false);
              }
            },
            onError: (e) {
          if (!mounted) return;
          final noModel = e.contains('language') ||
              e.contains('no_match') ||
              e.contains('not_available');
          setState(() {
            _listening = false;
            if (noModel) {
              _status = 'Dictation needs an offline language pack for your language. '
                  'Install it in your phone settings (AIS never sends audio away), '
                  'or type instead.';
            }
          });
          _nothingHeard();
        });
      } catch (_) {
        _voice = false;
      }
      if (mounted) setState(() {});
      if (!_voice) {
        if (mounted) setState(() => _status = 'Microphone unavailable or permission denied');
        return;
      }
    }
    // The typed query stays until a final result replaces it: a partial
    // result is often empty, and a session that heard nothing ends with one.
    setState(() => _listening = true);
    await _speech.listen((words, isFinal) {
      if (!isFinal || !mounted) return;
      setState(() => _listening = false);
      if (words.isEmpty) {
        _nothingHeard();
        return;
      }
      _q.text = words; // programmatic: onChanged does not fire
      _recallLive();   // and bring the Search tab forward
    });
    if (mounted) setState(() {});
  }

  void _nothingHeard() => ScaffoldMessenger.of(context)
      .showSnackBar(const SnackBar(content: Text('Nothing heard')));

  bool _isUrl(String v) => v.startsWith('http://') || v.startsWith('https://');

  // Fold commas to spaces and collapse runs, so "home, wifi" and "home   wifi"
  // both give the tags home + wifi. The engine itself tokenizes on spaces.
  String _normKeys(String s) =>
      s.replaceAll(',', ' ').trim().replaceAll(RegExp(r'\s+'), ' ');

  // A blob-backed value holds only an internal "blobs/<ts>.txt" path; the
  // content lives in that file. "Edit text" on such a row edits the CONTENT
  // (docRead/setValueText), never the path.
  bool _isBlob(String v) => v.startsWith('blobs/');

  // A multi-line paste is stored out-of-line as a blob; the record holds the path.
  // Resolution lives in the C engine (ais_embed_display), so no blob file is read
  // in Dart. Cache by absolute path (blobs are immutable) to skip the FFI on
  // rebuilds; an absent blob resolves to its path (uncached), so _notHere badges it.
  final Map<String, String> _blobCache = {};
  // Open a URL value in the external browser; a failed launch surfaces a hint.
  Future<void> _openUrl(String v) async {
    try {
      final uri = Uri.parse(v);
      if (!await canLaunchUrl(uri) ||
          !await launchUrl(uri, mode: LaunchMode.externalApplication)) {
        throw 'launch failed';
      }
    } catch (_) {
      if (!mounted) return;
      // A dead end is the wrong answer: the link is the user's data and they can
      // always paste it somewhere themselves. Offer that in the failure, where
      // they are, rather than making them find Copy in a menu.
      ScaffoldMessenger.of(context).showSnackBar(SnackBar(
        content: const Text("Couldn't open that link here"),
        action: SnackBarAction(
          label: 'COPY',
          onPressed: () {
            Clipboard.setData(ClipboardData(text: v));
            ScaffoldMessenger.of(context).showSnackBar(
                const SnackBar(content: Text('Link copied')));
          },
        ),
      ));
    }
  }

  // Render a record's value: a URL as a tappable link (long-press/drag still
  // selects), everything else verbatim. Callers handle encrypted/blob cases first.
  // [maxLines] bounds a list row so a huge paste cannot blow up its height.
  Widget _valueLabel(String v, ColorScheme cs, {int? maxLines}) {
    if (!_isUrl(v)) return SelectableText(_display(v), maxLines: maxLines);
    final shown = _display(v);
    // A link needs more than colour (colour-blind users) and must be reachable
    // by a screen reader / keyboard, which a bare TextSpan is not.
    return Semantics(
      link: true,
      label: 'Link: $shown',
      child: SelectableText.rich(
        TextSpan(
          text: shown,
          style: TextStyle(
            color: cs.primary,
            decoration: TextDecoration.underline,
            decorationColor: cs.primary,
          ),
          recognizer: TapGestureRecognizer()..onTap = () => _openUrl(v),
        ),
        maxLines: maxLines,
      ),
    );
  }

  // List rows render with plain Text, not _valueLabel: SelectableText with
  // maxLines RESERVES that many lines (a one-line row stood ~110dp tall) and
  // consumes the tap that should open the detail page. The detail page keeps
  // the selectable, tappable _valueLabel; here a URL is tinted only.
  Widget _rowLabel(String v, ColorScheme cs) => Text(
        _display(v),
        maxLines: 2,
        overflow: TextOverflow.ellipsis,
        style: _isUrl(v) ? TextStyle(color: cs.primary) : null,
      );

  String _display(String v) {
    if (!v.startsWith('blobs/')) return v; // inline value: no FFI, verbatim
    final e = _ais;
    if (e == null) return v;
    final full = '$_dir/$v';
    final cached = _blobCache[full];
    if (cached != null) return cached;
    final shown = e.display(v);
    if (shown != v) _blobCache[full] = shown; // don't cache an absent/unresolved blob
    return shown;
  }

  // Hand the display text to the OS share sheet. Desktop/Linux share_plus support
  // is limited, so a failure is a no-op with a hint rather than a crash.
  Future<void> _share(String text) async {
    try {
      await SharePlus.instance.share(ShareParams(text: text));
    } catch (_) {
      if (!mounted) return;
      ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text("Sharing isn't available here")));
    }
  }

  // "Not here": the value points at a file absent on THIS device -- an AIS blob
  // not yet synced down, or a local-file reference added elsewhere. http(s) URLs
  // and inline text always resolve. Display-only.
  //
  // Cached per value: the row builders call this for every visible row on every
  // rebuild, and File.existsSync() there stats the disk per frame while scrolling
  // (jank). Presence changes only when a blob syncs down or the library switches,
  // so the cache is cleared in _setView and in _changeStore.
  final Map<String, bool> _notHereCache = {};
  bool _notHere(String v) => _notHereCache[v] ??= _notHereCompute(v);
  bool _notHereCompute(String v) {
    try {
      var p = v;
      if (p.startsWith('aisc:@blobs/')) p = p.substring(6); // strip 'aisc:@'
      if (p.startsWith('blobs/')) return !File('$_dir/$p').existsSync();
      if (p.startsWith('http://') || p.startsWith('https://')) return false;
      if (p.startsWith('file://')) p = p.substring(7);
      final isLocal = p.startsWith('/') ||
          RegExp(r'^[A-Za-z]:[\\/]').hasMatch(p);
      if (isLocal) return !File(p).existsSync();
    } catch (_) {}
    return false;
  }

  Widget _notHereBadge(ColorScheme cs) => Padding(
        padding: const EdgeInsets.only(left: 6),
        child: Tooltip(
          message: 'Not on this device. Open it on the desktop, or mount that disk.',
          child: Icon(Icons.cloud_off, size: 16, color: cs.outline),
        ),
      );

  // Sync & backup. Three clearly-separated ways in, so they can't be confused:
  //   * A NEARBY DEVICE, live over Wi-Fi (Show a code / Scan or type a code).
  //   * A FILE you move by Drive / USB / email (Export / Import) -- no network.
  //   * A FOLDER another tool syncs (Keep a copy in a folder / Restore from one).
  Future<void> _syncSheet() async {
    if (!_canSync) return;
    final choice = await showModalBottomSheet<String>(
      context: context,
      isScrollControlled: true, // the sheet can be tall (nearby + file + folder); let it scroll
      builder: (ctx) => SafeArea(
        child: SingleChildScrollView(
          child: Column(
          mainAxisSize: MainAxisSize.min,
          children: [
            Padding(
              padding: const EdgeInsets.fromLTRB(16, 16, 16, 4),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                mainAxisSize: MainAxisSize.min,
                children: [
                  Text('Sync & backup',
                      style: Theme.of(ctx).textTheme.titleMedium),
                  const SizedBox(height: 2),
                  // No cloud copy, no trash: a second device IS the backup.
                  Text(
                      'Your notes live only on this device. Copying them to '
                      'another device, or to a file, is what backs them up.',
                      style: Theme.of(ctx).textTheme.bodySmall),
                  const SizedBox(height: 6),
                  Row(
                    children: [
                      Icon(
                          _lastSync == null
                              ? Icons.warning_amber_rounded
                              : Icons.check_circle_outline,
                          size: 16,
                          color: _lastSync == null
                              ? Theme.of(ctx).colorScheme.error
                              : Theme.of(ctx).colorScheme.primary),
                      const SizedBox(width: 6),
                      Expanded(
                        child: Text(_lastSyncLabel,
                            style: Theme.of(ctx)
                                .textTheme
                                .bodySmall
                                ?.copyWith(
                                    color: _lastSync == null
                                        ? Theme.of(ctx).colorScheme.error
                                        : null)),
                      ),
                    ],
                  ),
                ],
              ),
            ),
            _syncGroupLabel(ctx, 'A nearby device (same Wi-Fi)'),
            // The step people get wrong: this needs BOTH devices, at the same
            // time, one hosting and one joining. Said here, before either button
            // is tapped, rather than discovered by tapping the wrong one.
            Padding(
              padding: const EdgeInsets.fromLTRB(16, 0, 16, 8),
              child: Text(
                  'Keep both devices awake. Tap Show a code on one; on the other, '
                  'scan it with the camera, or tap Scan or type a code.',
                  style: Theme.of(ctx).textTheme.bodySmall),
            ),
            ...nearbySyncRows((c) => Navigator.pop(ctx, c)),
            const Divider(height: 24),
            _syncGroupLabel(ctx, 'A file (move it by Drive, USB, or email)'),
            ListTile(
              leading: const Icon(Icons.save_alt),
              title: const Text('Export to a file'),
              // Phones hand the file to the share sheet; desktops save it.
              subtitle: Text(Platform.isAndroid || Platform.isIOS
                  ? 'Send all your notes as a file'
                  : 'Save all your notes to a file'),
              onTap: () => Navigator.pop(ctx, 'export'),
            ),
            ListTile(
              leading: const Icon(Icons.folder_open),
              title: const Text('Import from a file'),
              subtitle: const Text('Merge in a file you exported on another device'),
              onTap: () => Navigator.pop(ctx, 'import'),
            ),
            // Not on iOS: file_selector_ios has no directory picker, so the
            // entry would do nothing (USING.txt points iOS at Export instead).
            if (!Platform.isIOS) ...[
              const Divider(height: 24),
              _syncGroupLabel(ctx, 'A shared folder (Syncthing or cloud)'),
              ListTile(
                leading: const Icon(Icons.folder_shared_outlined),
                title: Text(_syncFolder.isEmpty ? 'Set a sync folder' : 'Synced folder'),
                subtitle: Text(_syncFolder.isEmpty
                    // I5: a versioning cloud keeps old plaintext copies, which can
                    // defeat tombstones (a delete reappears); Syncthing does not.
                    ? 'A folder that Syncthing or a cloud drive copies to your other devices'
                    : folderLabel(_syncFolder)),
                onTap: () => Navigator.pop(ctx, 'folder'),
              ),
              if (_syncFolder.isNotEmpty)
                ListTile(
                  leading: const Icon(Icons.sync),
                  title: const Text('Sync now'),
                  subtitle: const Text('Get changes from your other devices and send yours'),
                  onTap: () => Navigator.pop(ctx, 'folder-sync'),
                ),
              if (_syncFolder.isNotEmpty)
                ListTile(
                  leading: const Icon(Icons.sync_disabled),
                  title: const Text('Stop folder sync'),
                  onTap: () => Navigator.pop(ctx, 'folder-off'),
                ),
            ],
            // Android only: the SAF keep-a-copy folder (see _pickBackupFolder).
            // The engine cannot POSIX-open a SAF tree, so this is a bundle
            // copy streamed natively, not the folder sync above.
            if (Platform.isAndroid)
              ListTile(
                leading: const Icon(Icons.inventory_2_outlined),
                title: Text(_backupTree.isEmpty
                    ? 'Keep a copy in a folder'
                    : 'Keeping a copy in a folder'),
                subtitle: Text(_backupTree.isEmpty
                    ? 'Survives uninstalling. Pick a cloud or Syncthing folder to survive losing the phone.'
                    : 'Refreshed after every change. Tap to move it.'),
                onTap: () => Navigator.pop(ctx, 'keep'),
              ),
            const SizedBox(height: 8),
          ],
        ),
        ),
      ),
    );
    switch (choice) {
      case 'host':
        await _syncHost();
        break;
      case 'join':
        await _syncJoin();
        break;
      case 'tag':
        await _tagSyncPane(''); // empty: the project is not offered to someone else
        break;
      case 'get':
        await showDialog<void>(
            context: context, builder: (_) => const GetAisDialog());
        break;
      case 'export':
        await _exportFile();
        break;
      case 'import':
        await _importFile();
        break;
      case 'folder':
        await _pickSyncFolder();
        break;
      case 'folder-sync':
        _runFolderSync(silent: false); // explicit "Sync now"
        break;
      case 'folder-off':
        setState(() => _syncFolder = '');
        await _saveSyncFolder('');
        break;
      case 'keep':
        await _pickBackupFolder();
        break;
    }
  }

  // Read/persist the per-index sync-folder path (a plain file next to the store).
  String _loadSyncFolder() {
    try {
      final f = File('$_dir/syncfolder');
      if (f.existsSync()) return f.readAsStringSync().trim();
    } catch (_) {}
    return '';
  }

  Future<void> _saveSyncFolder(String path) async {
    try {
      await File('$_dir/syncfolder').writeAsString(path);
    } catch (_) {}
  }

  // -- Uninstall survival (see survival.dart for the shared logic) --
  // Android hands ACTION_OPEN_DOCUMENT_TREE back as a content:// URI; scoped
  // storage means the C engine cannot POSIX-open anything under it, so the
  // whole index moves as ONE bundle file (ais_embed_export/import_bundle)
  // streamed by MainActivity over the ais/backup channel.

  String _loadBackupTree() {
    try {
      final f = File('$_dir/backuptree');
      if (f.existsSync()) return f.readAsStringSync().trim();
    } catch (_) {}
    return '';
  }

  Future<void> _saveBackupTree(String uri) async {
    try {
      await File('$_dir/backuptree').writeAsString(uri);
    } catch (_) {}
  }

  static const _backupName = 'ais-backup.aisb';

  // Export the index to a private temp file, then stream it into the kept
  // folder. False = no folder set, export failed, or the tree is gone
  // (folder deleted, permission revoked).
  Future<bool> _writeBackupCopy() async {
    final eng = _ais;
    if (eng == null || _backupTree.isEmpty) return false;
    final tmp = '$_dir/keepcopy.aisb';
    if (eng.exportBundle(tmp) != 0) return false;
    try {
      final ok = await _backupChannel.invokeMethod<bool>('exportToTree',
          {'tree': _backupTree, 'src': tmp, 'name': _backupName});
      return ok == true;
    } catch (_) {
      return false;
    } finally {
      try {
        File(tmp).deleteSync();
      } catch (_) {}
    }
  }

  // Fire-and-forget refresh after a change; a failure is reported once per
  // session, with the way to fix it.
  void _refreshBackupCopy() {
    if (_backupTree.isEmpty) return;
    _writeBackupCopy().then((ok) {
      if (ok) {
        _backupDirty = false;
        _stampBackup();
        return;
      }
      if (!mounted || _backupSaid) return;
      _backupSaid = true;
      ScaffoldMessenger.of(context).showSnackBar(SnackBar(
          content:
              const Text('Could not refresh the copy in your keep folder.'),
          action: SnackBarAction(
              label: 'Set folder', onPressed: _pickBackupFolder)));
    });
  }

  // Pick the SAF folder that keeps the copy. MainActivity persists the URI
  // permission; the first copy is written right away so the promise is tested
  // while the user is looking.
  Future<void> _pickBackupFolder() async {
    if (_ais == null) return;
    final messenger = ScaffoldMessenger.of(context);
    String? uri;
    try {
      uri = await _backupChannel.invokeMethod<String>('pickBackupTree');
    } catch (_) {
      messenger.showSnackBar(const SnackBar(
          content: Text('Not available on this device yet. '
              'Use Sync > Export to a file instead.')));
      return;
    }
    if (!mounted || uri == null || uri.isEmpty) return; // cancelled
    _backupTree = uri;
    await _saveBackupTree(uri);
    _backupSaid = false;
    final ok = await _writeBackupCopy();
    if (ok) {
      _backupDirty = false;
      _stampBackup();
    }
    if (!mounted) return;
    if (!ok) {
      _backupTree = '';
      await _saveBackupTree('');
    }
    setState(() {}); // the menu and the sheet read _lastSync
    messenger.showSnackBar(SnackBar(
        content: Text(ok
            ? 'Your notes are now copied to that folder.'
            : 'Could not write a copy there. Pick another folder.')));
  }

  // The one-time hint after the very first record lands on a phone: the store
  // it just went into dies with the app. Marked shown at once (a plain file
  // next to the store, like syncfolder), so it never nags.
  void _maybeKeepHint(int liveBefore, ScaffoldMessengerState messenger) {
    final flag = KeepHintFlag(_dir);
    if (!keepHintDue(
        mobile: _mobile, liveBefore: liveBefore, shown: flag.shown)) {
      return;
    }
    flag.markShown();
    // iOS has no SAF; until the native side grows a directory picker, the
    // honest action there is the existing export share-sheet. The index is
    // opted out of iCloud backup (_excludeFromICloud), so the hint says so.
    final android = widget.survival != null || Platform.isAndroid;
    messenger.showSnackBar(SnackBar(
        duration: const Duration(seconds: 12),
        content: Text(android
            ? 'Uninstalling AIS deletes your notes. Keep a copy in a folder to be safe.'
            : 'Nothing here is in iCloud. Export a copy now and then.'),
        action: SnackBarAction(
            label: android ? 'Set folder' : 'Export a copy',
            onPressed: android ? _pickBackupFolder : _exportFile)));
  }

  // The empty state's way back: pick the folder that holds a kept copy and
  // merge it in. Prefers the app-maintained ais-backup.aisb; the native side
  // falls back to the newest *.aisb (a dated manual export works too).
  Future<void> _restoreFromFolder() async {
    final h = widget.survival;
    if (h != null) {
      final ok = await h.pickAndRestore();
      if (!mounted || ok == null) return; // cancelled
      setState(() =>
          _restoreProblem = ok ? '' : 'No AIS copy found in that folder.');
      if (ok) _setView('timeline');
      return;
    }
    final eng = _ais;
    if (eng == null || _syncBlocks()) return;
    String? uri;
    try {
      uri = await _backupChannel.invokeMethod<String>('pickBackupTree');
    } catch (_) {
      if (mounted) {
        setState(() => _restoreProblem =
            'Not available on this device yet. Use Sync > Import from a file.');
      }
      return;
    }
    if (!mounted || uri == null || uri.isEmpty) return; // cancelled
    final tmp = '$_dir/restore.aisb';
    bool? got;
    try {
      got = await _backupChannel.invokeMethod<bool>(
          'importFromTree', {'tree': uri, 'dest': tmp, 'name': _backupName});
    } catch (_) {
      got = false;
    }
    if (!mounted) return;
    if (got != true) {
      setState(() => _restoreProblem = 'No AIS copy found in that folder.');
      return;
    }
    final before = eng.countLive();
    final rc = eng.importBundle(tmp);
    try {
      File(tmp).deleteSync();
    } catch (_) {}
    if (!mounted) return;
    if (rc != 0) {
      setState(() => _restoreProblem = rc == -2
          ? 'That copy is from a newer AIS. Update this app first.'
          : 'Could not read the copy in that folder.');
      return;
    }
    // The folder that held the copy stays the keep folder, and they clearly
    // know about keeping one: no hint at the next save.
    _backupTree = uri;
    await _saveBackupTree(uri);
    KeepHintFlag(_dir).markShown();
    _markSynced();
    if (!mounted) return;
    setState(() => _restoreProblem = '');
    _setView('timeline');
    ScaffoldMessenger.of(context).showSnackBar(
        SnackBar(content: Text('Restored.${_mergeDetail(before)}')));
  }

  // Beside the index (<dir>_project), as _lastsync is: per device and per
  // library, and never synced.
  String _loadProject() {
    if (_dir.isEmpty) return '';
    try {
      final f = File('${_dir}_project');
      return f.existsSync() ? foldKey(f.readAsStringSync().trim()) : '';
    } catch (_) {
      return '';
    }
  }

  void _storeProject(String k) {
    if (_dir.isEmpty) return;
    try {
      final f = File('${_dir}_project');
      if (k.isEmpty) {
        if (f.existsSync()) f.deleteSync();
      } else {
        f.writeAsStringSync(k);
      }
    } catch (_) {}
  }

  // The project changed: the chip and the view in front follow.
  void _applyProject(String k) {
    _project = k;
    _storeProject(k);
    _setView(_view);
  }

  // Chosen from the Tags view only. The first project ever chosen on this
  // library gets the one-time explanation.
  void _setProject(String k) {
    var first = !_projectSaid;
    _projectSaid = true;
    if (_dir.isNotEmpty) {
      try {
        final f = File('${_dir}_project_said');
        first = !f.existsSync();
        f.writeAsStringSync('1');
      } catch (_) {}
    }
    _applyProject(k);
    if (first && mounted) {
      ScaffoldMessenger.of(context)
        ..clearSnackBars()           // drop the queue
        ..removeCurrentSnackBar()    // and the one showing, at once
        ..showSnackBar(SnackBar(
            content: Text('Working in $k on this device. New items get this tag.')));
    }
  }

  // Leaving is undoable while the snackbar shows.
  void _leaveProject() {
    final old = _project;
    if (old.isEmpty) return;
    _applyProject('');
    // Shown at once, the queue dropped: Undo has 5 s.
    ScaffoldMessenger.of(context)
      ..clearSnackBars()
      ..removeCurrentSnackBar()
      ..showSnackBar(SnackBar(
      content: Text('Left $old'),
      duration: const Duration(seconds: 5),
      action: SnackBarAction(label: 'UNDO', onPressed: () => _applyProject(old)),
      ));
  }

  // The engine keeps no empty tag: a project whose items are all gone ends.
  void _endProject() {
    final old = _project;
    _project = '';
    _storeProject('');
    if (mounted) {
      ScaffoldMessenger.of(context)
        ..clearSnackBars()
        ..removeCurrentSnackBar()
        ..showSnackBar(
            SnackBar(content: Text('Nothing left in $old. The project ended.')));
    }
  }

  // Inside a project a row's tag line does not repeat the project.
  String _metaKeys(String keys) {
    if (_project.isEmpty || keys.isEmpty) return keys;
    return keys
        .split(RegExp(r'\s+'))
        .where((t) => t.isNotEmpty && foldKey(t) != _project)
        .join(' ');
  }

  bool _filedUnderKeys(String keys, String tag) => keysHold(keys, tag, _syn);
  bool _filedUnder(int id, String tag) => _filedUnderKeys(_keysFor(id), tag);

  String get _searchHint => _project.isEmpty
      ? 'Type tags, then Search.'
      : 'Type tags to search inside $_project.';

  // Tapping the chip's name: switch, leave, and where it is kept.
  Future<void> _projectMenu(BuildContext chipCtx) async {
    final box = chipCtx.findRenderObject() as RenderBox;
    final overlay = Overlay.of(context).context.findRenderObject() as RenderBox;
    final pos = RelativeRect.fromRect(
        Rect.fromPoints(
            box.localToGlobal(Offset.zero, ancestor: overlay),
            box.localToGlobal(box.size.bottomLeft(Offset.zero), ancestor: overlay)),
        Offset.zero & overlay.size);
    final a = await showMenu<String>(
      context: context,
      position: pos,
      items: [
        const PopupMenuItem(value: 'switch', child: Text('Switch project')),
        const PopupMenuItem(value: 'leave', child: Text('Leave project')),
        PopupMenuItem<String>(
            enabled: false,
            height: 36,
            child: Text('Kept on this device',
                style: Theme.of(context).textTheme.bodySmall)),
      ],
    );
    if (!mounted) return;
    if (a == 'switch') _setView('tags');
    if (a == 'leave') _leaveProject();
  }

  // The chip in the search bar: the tag icon, the name, a cross.
  Widget _projectChip(ColorScheme cs) => Padding(
        padding: const EdgeInsets.only(left: 8, right: 4),
        child: Builder(
          builder: (chipCtx) => ConstrainedBox(
            constraints: BoxConstraints(
                maxWidth: MediaQuery.of(context).size.width * 0.45),
            child: InputChip(
              avatar: const Icon(Icons.label, size: 18),
              label: Text(_project, overflow: TextOverflow.ellipsis),
              tooltip: 'Project',
              onPressed: () => _projectMenu(chipCtx),
              onDeleted: _leaveProject,
              deleteButtonTooltipMessage: 'Leave project',
              visualDensity: _chipDensity,
            ),
          ),
        ),
      );

  // Under a project's results: the scope, and the same search once over all
  // items (the chip stays; the next search is inside the project again).
  Widget _scopeFooter(ColorScheme cs) => Padding(
        padding: const EdgeInsets.fromLTRB(16, 20, 16, 8),
        child: Wrap(
          alignment: WrapAlignment.center,
          crossAxisAlignment: WrapCrossAlignment.center,
          children: [
            Text(
                'Only items tagged $_resultScope${alsoSynonyms(_syn, [_resultScope])}. ',
                style: Theme.of(context)
                    .textTheme
                    .bodySmall
                    ?.copyWith(color: cs.onSurfaceVariant)),
            TextButton(
              onPressed: () {
                _searchAll = true;
                _recall();
              },
              child: const Text('Search all items'),
            ),
          ],
        ),
      );

  // Beside the index (<dir>_lastsync), never inside it: see _lastSync.
  void _loadLastSync() {
    try {
      final f = File('${_dir}_lastsync');
      if (f.existsSync()) {
        _lastSync = DateTime.tryParse(f.readAsStringSync().trim());
      } else {
        _lastSync = null;
      }
    } catch (_) {
      _lastSync = null;
    }
  }

  // An engine to sync, or the test seam that stands in for one.
  bool get _canSync => _ais != null || widget.syncTag != null;

  // What a test reads after a sync: the keep-a-copy refresh flag and the
  // last-backup stamp.
  @visibleForTesting
  (bool, DateTime?) get syncMarksForTest => (_backupDirty, _lastSync);

  // Every converging route calls this: Host, Join, a folder pass, a file import.
  void _markSynced() {
    _backupDirty = true; // every converging route can change the index
    _stampBackup();
  }

  // A refreshed keep-a-copy is a backup too, but changes nothing here.
  void _stampBackup() {
    _lastSync = DateTime.now();
    try {
      File('${_dir}_lastsync').writeAsStringSync(_lastSync!.toIso8601String());
    } catch (_) {}
  }

  void _saveLastSync() => _markSynced();

  // "just now" / "3 hours ago" / "12 Mar 2026": vague near, exact far. The
  // menu and the Sync sheet both show this, so they never disagree.
  String get _lastSyncLabel {
    final t = _lastSync;
    if (t == null) return 'Not backed up yet';
    final d = DateTime.now().difference(t);
    if (d.inMinutes < 2) return 'Last backed up just now';
    if (d.inMinutes < 60) return 'Last backed up ${d.inMinutes} minutes ago';
    if (d.inHours < 24) {
      return 'Last backed up ${d.inHours} hour${d.inHours == 1 ? '' : 's'} ago';
    }
    if (d.inDays < 30) {
      return 'Last backed up ${d.inDays} day${d.inDays == 1 ? '' : 's'} ago';
    }
    return 'Last backed up ${t.day} ${_months[t.month - 1]} ${t.year}';
  }

  // Pick a shared folder and run the first pass. The folder is REMEMBERED ONLY IF
  // THAT PASS WORKS, so a remembered folder that cannot be read is never
  // re-reported at every launch. Android's picker returns a SAF tree (a persisted
  // grant, like the keep-a-copy folder); the pass mirrors it.
  Future<void> _pickSyncFolder() async {
    if (_ais == null || _syncBlocks()) return;
    final messenger = ScaffoldMessenger.of(context);
    String? dir;
    try {
      dir = Platform.isAndroid
          ? await _backupChannel.invokeMethod<String>('pickBackupTree')
          : await getDirectoryPath();
    } catch (_) {
      dir = null;
    }
    if (!mounted) return;
    if (dir == null || dir.isEmpty) return;   // cancelled, or no picker on this platform
    await _tryFolder(dir, messenger);
  }

  // _folderPass's code for a pass abandoned before it wrote (see the re-check).
  static const int _folderPassDropped = 1;

  // One folder pass, returning the engine's code (0 synced; see syncFolderProblem).
  // A path goes straight to the engine. A tree is mirrored: peer bundles in,
  // prune to what the tree holds, the engine's pass on the mirror, our own
  // bundle out. -4 when the tree cannot be listed (grant revoked, folder gone),
  // -6 when the merge applied but our bundle could not be written back.
  Future<int> _folderPass(String folder, {bool force = false}) async {
    final eng = _ais;
    if (eng == null) return -1;
    if (!isTreeUri(folder)) return eng.syncFolderCode(folder, force: force);
    final mirror = Directory('$_dir/foldmirror');
    List<Object?>? names;
    try {
      names = await _backupChannel.invokeMethod<List<Object?>>(
          'mirrorTreeIn', {'tree': folder, 'dest': mirror.path});
    } catch (_) {
      names = null;
    }
    if (names == null) return -4;
    // The await above let the UI run: a Join, an import or an encrypted save
    // may now hold the handle on another isolate, or the library was switched
    // and ENG is closed. The pass is dropped; the next save or open runs one.
    if (_syncBusy || !identical(_ais, eng)) return _folderPassDropped;
    pruneMirror(mirror, names.whereType<String>().toSet());
    final code = eng.syncFolderCode(mirror.path, force: force);
    if (code != 0) return code;
    final own = ownBundleName(_dir);
    if (own == null) return -6;
    bool ok;
    try {
      ok = await _backupChannel.invokeMethod<bool>('exportToTree',
              {'tree': folder, 'src': '${mirror.path}/$own', 'name': own}) ==
          true;
    } catch (_) {
      ok = false;
    }
    return ok ? 0 : -6;
  }

  // Run one pass against DIR and keep it only on success, so neither the picker
  // nor the "Sync anyway" override can leave a folder set that does not work.
  // FORCE accepts a folder that is merely empty (a replaced stick, a cleared share).
  Future<void> _tryFolder(String dir, ScaffoldMessengerState messenger,
      {bool force = false}) async {
    if (_ais == null) return;
    final code = await _folderPass(dir, force: force);
    if (code == _folderPassDropped) {
      _syncBlocks();
      return;
    }
    final problem = AisEngine.syncFolderProblem(code);
    if (!mounted) return;
    if (problem == null) {
      setState(() => _syncFolder = dir);
      _saveSyncFolder(dir);
      _syncFolderSaid = '';
      _lastSync = DateTime.now();
      _saveLastSync();
      messenger.showSnackBar(SnackBar(content: Text('Syncing with ${folderLabel(dir)}')));
      _setView(_view);
      return;
    }
    // Forcing hit the same refusal: an older bundled engine has no forcing entry
    // point, so the button cannot do what it offers.
    messenger.showSnackBar(SnackBar(
        content: Text(force && code == -5
            ? 'This app version cannot override that. Update the app.'
            : problem),
        action: (!force && code == -5)
            ? SnackBarAction(
                label: 'Use it anyway',
                onPressed: () => _tryFolder(dir, messenger, force: true))
            : null));
  }

  // A LAN Host/Join sync runs on a BACKGROUND isolate holding the SAME engine
  // handle; flock on the shared fd does not exclude it, so a concurrent UI-isolate
  // write would race the store. Blocks a mutating action while any sync is in
  // flight (reads stay available) and warns; reads true when blocked.
  bool _syncBlocks() {
    if (!_syncBusy) return false;
    if (mounted) {
      ScaffoldMessenger.of(context).showSnackBar(const SnackBar(
          content: Text('A sync is running. Finish it first.')));
    }
    return true;
  }

  // One folder-sync pass (local file I/O; on Android the mirror copy awaits the
  // platform). Refreshes the view on a merge. Skipped while a LAN sync holds the
  // handle (avoids the same cross-isolate race). A pass asked for while one is
  // in flight runs once after it, so the save that asked is not left unpushed.
  Future<void> _runFolderSync({bool silent = true}) async {
    if (_ais == null || _syncFolder.isEmpty || _syncBusy) return;
    if (_folderPassBusy) {
      _folderPassAgain = true;
      return;
    }
    _folderPassBusy = true;
    final before = _ais!.countLive();
    int code;
    try {
      code = await _folderPass(_syncFolder);
    } finally {
      _folderPassBusy = false;
    }
    if (_folderPassAgain) {
      _folderPassAgain = false;
      _runFolderSync(silent: true);
    }
    if (_ais == null || code == _folderPassDropped) return;
    final problem = AisEngine.syncFolderProblem(code);
    if (problem == null) {
      // Clear on ANY success, so the same problem is reported again if it returns.
      _syncFolderSaid = '';
      _markSynced();
      if (mounted) _setView(_view);
    }
    if (!mounted) return;
    // A FAILURE is always reported, even from a background pass; only success is quiet.
    if (problem != null) {
      // Once per problem: this pass runs at open and after every save.
      if (problem != _syncFolderSaid) {
        _syncFolderSaid = problem;
        ScaffoldMessenger.of(context).showSnackBar(SnackBar(
            content: Text(problem),
            action: code == -5
                ? SnackBarAction(
                    label: 'Sync anyway',
                    onPressed: () => _forceFolderSync(_syncFolder))
                : null));
      }
    } else if (!silent) {
      ScaffoldMessenger.of(context).showSnackBar(
          SnackBar(content: Text('Folder synced.${_mergeDetail(before)}')));
    }
  }

  // Use the folder as it now stands (a replaced stick, an emptied share); this
  // still creates nothing. Same cross-isolate guard as _runFolderSync: reachable
  // from a SnackBar action that outlives the message, so a LAN sync can have
  // started holding the engine handle in between.
  void _forceFolderSync(String dir) {
    if (_ais == null || _syncBlocks()) return;
    _tryFolder(dir, ScaffoldMessenger.of(context), force: true);
  }

  Widget _syncGroupLabel(BuildContext ctx, String text) => Padding(
        padding: const EdgeInsets.fromLTRB(16, 12, 16, 4),
        child: Align(
          alignment: Alignment.centerLeft,
          child: Text(text,
              style: Theme.of(ctx).textTheme.labelMedium?.copyWith(
                  color: Theme.of(ctx).colorScheme.primary)),
        ),
      );

  // Export the whole index to a single plaintext "aisb" bundle. Desktop gets a
  // native Save dialog; mobile has no browsable filesystem, so it writes a temp
  // copy and hands it to the OS share sheet. The write is fast: it runs inline.
  Future<void> _exportFile() async {
    if (_ais == null) return;
    final messenger = ScaffoldMessenger.of(context);

    if (Platform.isAndroid || Platform.isIOS) {
      // Dated, so repeated exports form a series instead of replacing each other.
      final now = DateTime.now();
      final stamp = '${now.year.toString().padLeft(4, '0')}'
          '${now.month.toString().padLeft(2, '0')}'
          '${now.day.toString().padLeft(2, '0')}';
      final tmp = await getTemporaryDirectory();
      final path = '${tmp.path}/ais-backup-$stamp.aisb';
      final rc = _ais!.exportBundle(path);
      if (!mounted) return;
      if (rc != 0) {
        messenger.showSnackBar(
            const SnackBar(content: Text('Could not write the export file.')));
        return;
      }
      try {
        final result = await SharePlus.instance.share(
            ShareParams(files: [XFile(path)], text: 'AIS backup'));
        if (!mounted) return;
        // This file sits in the CACHE directory -- the only place an app can
        // write before the user picks a destination -- and the OS may delete it
        // whenever it likes, so a dismissed share has left them nothing.
        if (result.status == ShareResultStatus.success) {
          _markSynced();
          messenger.showSnackBar(const SnackBar(
              content: Text('Backup saved. Keep it somewhere off this device.')));
        } else {
          messenger.showSnackBar(const SnackBar(
              content: Text('Not saved anywhere yet: pick a destination to keep the backup.')));
        }
      } catch (_) {
        if (mounted) {
          messenger.showSnackBar(
              const SnackBar(content: Text("Sharing isn't available here")));
        }
      }
      return;
    }

    final downloads = await getDownloadsDirectory();
    final location = await getSaveLocation(
      acceptedTypeGroups: const [
        XTypeGroup(label: 'AIS bundle', extensions: ['aisb'])
      ],
      suggestedName: 'ais-backup.aisb',
      initialDirectory: downloads?.path,
    );
    if (location == null || _ais == null) return; // cancelled
    final rc = _ais!.exportBundle(location.path);
    if (!mounted) return;
    // A file the user chose the location of IS saved, so it counts as a backup.
    if (rc == 0) _markSynced();
    messenger.showSnackBar(SnackBar(
        content: Text(rc == 0
            ? 'Backup saved to ${location.path}'
            : 'Could not write the file. Check the folder path.')));
  }

  // Import a plaintext bundle file and merge it into this index (same
  // tombstone-union LWW merge as live sync). File I/O only, no network.
  Future<void> _importFile() async {
    if (_ais == null) return;
    final messenger = ScaffoldMessenger.of(context);
    // On mobile the SAF picker filters by MIME, and the custom .aisb extension
    // maps to none -- so don't constrain the type group there, or the file
    // becomes unselectable. Desktop filters to .aisb for a tidy dialog.
    final mobile = Platform.isAndroid || Platform.isIOS;
    final file = await openFile(
      acceptedTypeGroups: mobile
          ? const []
          : const [XTypeGroup(label: 'AIS bundle', extensions: ['aisb'])],
      initialDirectory: mobile ? null : (await getDownloadsDirectory())?.path,
    );
    if (file == null || _ais == null) return; // cancelled
    final before = _ais!.countLive();
    final rc = _ais!.importBundle(file.path);
    if (!mounted) return;
    final String msg;
    switch (rc) {
      case 0:
        msg = 'Imported.${_mergeDetail(before)}';
        _markSynced();
        break;
      case -2:
        msg = 'This file was made by a newer AIS. Update the app and try again.';
        break;
      default:
        // A bookmarks or links file fed to the bundle import: point at the
        // import that reads it, rather than leaving "couldn't read".
        final lower = file.name.toLowerCase();
        msg = (lower.endsWith('.csv') || lower.endsWith('.html') || lower.endsWith('.htm'))
            ? 'This is not an AIS file. For Pocket, Raindrop or browser bookmarks, use Menu, Import bookmarks.'
            : 'Couldn’t read that file. Pick one made with Export.';
    }
    messenger.showSnackBar(SnackBar(content: Text(msg)));
    if (rc == 0) _setView(_view); // refresh with merged records
  }

  // Links from another app (import.h). Runs on a background isolate with the
  // shared handle, so other writes are held off meanwhile, as for a sync.
  Future<void> _importLinks() async {
    if (_ais == null || _syncBlocks()) return;
    final messenger = ScaffoldMessenger.of(context);
    final mobile = Platform.isAndroid || Platform.isIOS;
    // Several files at once: Pocket's zip holds one part_NNNNNN.csv per few
    // thousand links. No type filter on mobile, for the reason in _importFile.
    final files = await openFiles(
      acceptedTypeGroups: mobile
          ? const []
          : const [
              XTypeGroup(label: 'Bookmarks or links', extensions: ['html', 'htm', 'csv'])
            ],
      initialDirectory: mobile ? null : (await getDownloadsDirectory())?.path,
    );
    if (files.isEmpty || _ais == null || _syncBlocks()) return;
    final eng = _ais!;
    _flushPendingDeletes();
    final before = eng.countLive();
    final firstId = eng.nextId();
    var put = 0;
    var marker = '';
    final problems = <String>[];
    _syncBusy = true;
    try {
      for (final f in files) {
        final (rc, m) = await eng.importLinksAsync(f.path);
        if (rc >= 0) {
          put += rc;
          marker = m;
        } else {
          problems.add(_linksProblem(rc, f.name));
        }
      }
    } finally {
      _syncBusy = false;
    }
    if (!mounted) return;
    final lastId = eng.nextId();
    final fresh = eng.countLive() - before;
    final String msg;
    if (put == 0) {
      msg = problems.isNotEmpty ? problems.join('\n') : 'No links found in the file.';
    } else if (fresh <= 0) {
      msg = 'Nothing new. These links are already here.';
    } else {
      _backupDirty = true;
      final already = put - fresh;
      msg = 'Imported $fresh link${fresh == 1 ? '' : 's'}'
          '${marker.isNotEmpty ? ' under "$marker"' : ''}'
          '${already > 0 ? ' ($already already here)' : ''}.'
          '${problems.isNotEmpty ? '\n${problems.join('\n')}' : ''}';
      if (marker.isNotEmpty) {
        _q.text = marker; // show the batch where it landed
        _setView('recall'); // runs the recall: the query is non-empty
      }
    }
    messenger.showSnackBar(SnackBar(
      content: Text(msg),
      duration: const Duration(seconds: 8),
      action: (put > 0 && fresh > 0 && lastId > firstId)
          ? SnackBarAction(
              label: 'Undo', onPressed: () => _undoImport(firstId, lastId))
          : null,
    ));
  }

  String _linksProblem(int rc, String name) {
    switch (rc) {
      case -2:
        return 'No url column in $name. Pick a Pocket, Instapaper or Raindrop '
            '.csv, or a bookmarks .html.';
      case -4:
        return '$name is UTF-16 text. Save it as UTF-8 CSV first.';
      case -5:
        return '$name is a zip. Open it, then pick the .csv inside.';
      default:
        return 'Couldn’t read $name.';
    }
  }

  // Undo an import: delete the run of ids it created (the id counter read either
  // side of the call), nothing else. A record the import merged into has an
  // older id and keeps the key it gained.
  Future<void> _undoImport(int from, int to) async {
    if (_ais == null || _syncBlocks()) return;
    final messenger = ScaffoldMessenger.of(context);
    _flushPendingDeletes(); // one writer: settle what is pending before the isolate
    _syncBusy = true;
    int n;
    try {
      n = await _ais!.delRangeAsync(from, to);
    } finally {
      _syncBusy = false;
    }
    if (!mounted) return;
    _backupDirty = true;
    _setView(_view);
    messenger.showSnackBar(SnackBar(
        content: Text('Import undone. $n link${n == 1 ? '' : 's'} removed.')));
  }

  // Join: connect to a device that is hosting; both converge (bidirectional).
  // Prefill (URL, token) arrives from a scanned ais:// QR (see _handleLink).
  Future<void> _syncJoin(
      {String? prefillUrl, String? prefillToken, bool afterTimeout = false}) async {
    final typed = await askJoinCode(context,
        prefillUrl: prefillUrl,
        prefillToken: prefillToken,
        afterTimeout: afterTimeout,
        isFar: AisIndex.urlIsFar);
    if (typed == null || _ais == null) return;
    final (url, token) = typed;
    if (url.isEmpty || token.isEmpty) return;
    await _runJoin(url, token, retryOffered: afterTimeout);
  }

  // Run the bidirectional join for an address + token, whether typed into the
  // Join dialog or parsed from a scanned ais:// link. Blocks the UI while the
  // sync isolate holds the shared engine handle (a data race otherwise).
  Future<void> _runJoin(String url, String token, {bool retryOffered = false}) async {
    if (_ais == null || !mounted) return;
    final messenger = ScaffoldMessenger.of(context);
    if (_syncBusy) {
      messenger.showSnackBar(const SnackBar(
          content: Text('A sync is already running. Finish it first.')));
      return;
    }
    _flushPendingDeletes(); // commit any in-flight delete BEFORE the sync isolate starts
    final before = _ais!.countLive();   // to say what the merge actually did
    _syncBusy = true;
    // A failed isolate reads as no peer, and busy is cleared whatever happens:
    // left set, it would block every later sync and write until a restart.
    int rc;
    try {
      final fut = _ais!.pullAsync(url, token, bidir: true);
      // Handled at once: the dialog's builder runs a frame later, and an error
      // before then would go unhandled.
      final done = fut.then((v) => v, onError: (_) => -2);
      await showDialog<bool>(
        context: context,
        barrierDismissible: false,
        builder: (_) => _SyncWaitDialog(
            title: 'Scan or type a code',
            waiting: 'Syncing...',
            note: 'You can hide this; the result is still reported.',
            done: done),
      );
      rc = await fut;
    } catch (_) {
      rc = -2;
    } finally {
      _syncBusy = false;
    }
    if (!mounted) return;
    // Every outcome is announced, hidden dialog or not: a join gives up after 10s
    // (embed_pull's LAN timeout), inside the same interaction, and silence reads as
    // success. Hidden and failed looked exactly like synced, and the records that
    // never arrived were not missed until later. Host still keeps its silence: that
    // wait is five minutes, and a snackbar that late is a surprise.
    final String msg;
    switch (rc) {
      case 0:
        msg = 'Synced. Both devices now have the same items.'
            '${_mergeDetail(before)}';
        _markSynced();
        break;
      case 1:
        // Half done: their records ARE here, so this is not a failure.
        msg = 'Half done. Nothing was lost. Sync again to finish.';
        _markSynced();
        break;
      case 2:
        msg = 'Almost done. Sync once more to finish.';
        _markSynced();
        break;
      case -1:
        msg = 'That address looks wrong. Use http://host:port.';
        break;
      default:
        msg = "Couldn't connect. Check both devices are on the same Wi-Fi "
            'and the code is still showing.';
    }
    messenger.showSnackBar(SnackBar(content: Text(msg)));
    if (rc >= 0) _setView(_view); // a half-done sync still merged theirs
    // iOS asks "allow local network access" on the first connection to a LAN
    // address, and until the user answers every attempt fails at once; the
    // alert is read on the join's own 10 s budget. Offer the same join again,
    // once, with the fields still filled.
    if (rc == -2 && Platform.isIOS && !retryOffered && mounted) {
      await _syncJoin(prefillUrl: url, prefillToken: token, afterTimeout: true);
    }
  }

  // Host: wait for another device to join; both converge (bidirectional).
  Future<void> _syncHost() async {
    if (_ais == null) return;
    final messenger = ScaffoldMessenger.of(context);
    if (_syncBusy) {
      messenger.showSnackBar(const SnackBar(
          content: Text('A sync is already running. Finish it first.')));
      return;
    }
    final ip = await _lanIp();
    if (!mounted) return;
    if (ip == null) {
      messenger.showSnackBar(const SnackBar(
          content: Text("Couldn't find your Wi-Fi address. Are you on Wi-Fi?")));
      return;
    }
    // 8766 is the default both ends assume, but it can be taken by a sync still
    // releasing it or by anything else. The port travels in the QR and in the
    // printed address, so stepping to the next free one still pairs.
    final port = await _freeSyncPort();
    if (!mounted) return;
    if (port == 0) {
      messenger.showSnackBar(const SnackBar(
          content: Text("Couldn't start a sync. Try again in a moment.")));
      return;
    }
    final token = _genToken();
    // The same ais:// pairing link the desktop web host encodes, so one QR format
    // feeds the one deep-link handler (see _handleLink).
    final link =
        'ais://sync?host=${Uri.encodeQueryComponent('$ip:$port')}&token=$token';
    final detail = 'http://$ip:$port\ncode: $token\n\n'
        'desktop:  ais --sync http://$ip:$port --token $token';

    _flushPendingDeletes(); // commit any in-flight delete BEFORE the sync isolate starts
    final before = _ais!.countLive();   // to say what the merge actually did
    _syncBusy = true;
    _keepAwake(true);                   // the QR has to stay visible to be scanned
    // As in _runJoin: a failed isolate reads as no peer, and busy and the
    // screen lock are released whatever happens.
    var hidden = false;
    int rc;
    try {
      final fut = _ais!.serveAsync(port, token, bidir: true); // blocks up to ~300s
      final done = fut.then((v) => v, onError: (_) => -2); // as in _runJoin
      hidden = await showDialog<bool>(
            context: context,
            barrierDismissible: false,
            builder: (_) => _SyncWaitDialog(
                title: 'Show a code',
                qrData: link,
                commandLabel: 'Or type the address and code on the other device:',
                command: detail,
                intro: 'On your OTHER device: point its camera at this code and tap '
                    'the link, or open AIS, tap Sync & backup, choose Scan or type '
                    'a code and type what is below. Keep this screen open.',
                waiting: 'Waiting for the other device...',
                note: 'Keep AIS open until the other device has joined.',
                done: done),
          ) ??
          false;
      rc = await fut;
    } catch (_) {
      rc = -2;
    } finally {
      _syncBusy = false;
      _keepAwake(false);                // release it however the wait ended
    }
    if (!mounted) return;
    // A hidden dialog that then timed out must not surprise with a late failure
    // snackbar up to five minutes later; a success, whole or half, is still announced.
    if (hidden && rc < 0) return;
    final String msg;
    switch (rc) {
      case 0:
        msg = 'Synced. Both devices now have the same items.'
            '${_mergeDetail(before)}';
        _markSynced();
        break;
      case 1:
        msg = 'Half done. Nothing was lost. Sync again to finish.';
        _markSynced();
        break;
      case 2:
        // A record here outlived a delete that arrived in this round; the news
        // of that could not go out until the next one (see AIS_SYNC_AGAIN).
        msg = 'Almost done. Sync once more to finish.';
        _markSynced();
        break;
      case -3:
        msg = "Couldn't start a sync. Try again in a moment.";
        break;
      default:
        msg = 'That code expired before anyone joined. Tap Sync again for a fresh one.';
    }
    messenger.showSnackBar(SnackBar(content: Text(msg)));
    if (rc >= 0) _setView(_view); // a half-done sync still merged theirs
  }

  // What a sync actually did, in records. Moving nothing is the correct outcome
  // when both devices are in step, and must be distinguishable from a failure.
  String _mergeDetail(int before) {
    if (_ais == null || before < 0) return '';
    final after = _ais!.countLive();
    if (after < 0) return '';
    if (after > before) {
      final n = after - before;
      return ' $n new item${n == 1 ? '' : 's'} arrived.';
    }
    if (after < before) {
      final n = before - after;
      return n == 1
          ? ' 1 item deleted on the other device was deleted here too.'
          : ' $n items deleted on the other device were deleted here too.';
    }
    return ' Nothing new. Both devices already match.';
  }

  // ---- Sync one tag (tag_sync.dart): the records under one tag, both ways.
  // Each route below mirrors its whole-index twin (_syncHost, _syncJoin,
  // _runJoin) with one difference on purpose: a tag sync leaves the device
  // as unsynced and unbacked as it was, so none calls _markSynced.

  // (records, locked) for [tag], counted once per flow and off the UI isolate
  // (the count walks the whole store). The engine is the judge of a tag; with
  // neither engine nor seam, the Dart copy of its rule.
  Future<(int, int)?> _tagCountOf(String tag) async {
    final seam = widget.tagCount;
    if (seam != null) return seam(tag);
    final e = _ais;
    if (e != null) {
      try {
        return await e.tagCountAsync(tag);
      } catch (_) {
        return null;
      }
    }
    return tagSyncable(tag) ? (0, 0) : null;
  }

  bool _isFar(String url) => (widget.urlIsFar ?? AisIndex.urlIsFar)(url);

  Future<TagSyncResult> _syncTag(String tag, String token, {String? url, int port = 0}) {
    final seam = widget.syncTag;
    if (seam != null) return seam(tag, token, url: url, port: port);
    return _ais!.syncTagAsync(tag, token, url: url, port: port);
  }

  // The pane, from the Sync & backup sheet (empty) or from a Tags row (that
  // tag). The pane checks the tag by the Dart rule, which is the engine's.
  Future<void> _tagSyncPane(String initial) async {
    final picked = await askTagSync(context, initial: initial, lookup: _tagMatches);
    if (picked == null || !mounted) return;
    final (mode, tag) = picked;
    if (mode == 'host') {
      await _tagHost(tag);
    } else {
      await _tagJoinTyped(tag);
    }
  }

  void _tagBusySaid() {
    ScaffoldMessenger.of(context).showSnackBar(const SnackBar(
        content: Text('A sync is already running. Finish it first.')));
  }

  Future<void> _tagHost(String tag) async {
    if (!_canSync) return;
    final messenger = ScaffoldMessenger.of(context);
    if (_syncBusy) return _tagBusySaid();
    final counts = await _tagCountOf(tag);
    if (!mounted) return;
    if (counts == null) {
      messenger.showSnackBar(const SnackBar(content: Text(kTagRefused)));
      return;
    }
    _loadSyn();
    if (!await askTagHost(context, tag, counts.$1, counts.$2,
            stay: synonymsOf(_syn, tag)) ||
        !mounted) {
      return;
    }
    if (_syncBusy) return _tagBusySaid(); // a scanned link may have started one meanwhile
    final ip = await _lanIp();
    if (!mounted) return;
    if (ip == null) {
      messenger.showSnackBar(const SnackBar(
          content: Text("Couldn't find your Wi-Fi address. Are you on Wi-Fi?")));
      return;
    }
    final port = await _freeSyncPort();
    if (!mounted) return;
    if (port == 0) {
      messenger.showSnackBar(const SnackBar(
          content: Text("Couldn't start a sync. Try again in a moment.")));
      return;
    }
    final token = _genToken();
    final link = tagLink('$ip:$port', token, tag);
    final detail = tagHostDetail('$ip:$port', token, tag);

    _flushPendingDeletes(); // commit any in-flight delete BEFORE the sync isolate starts
    _syncBusy = true;
    _keepAwake(true);
    var hidden = false;
    TagSyncResult r;
    try {
      final fut = _syncTag(tag, token, port: port); // blocks up to ~300s
      final done = fut.then((r) => r.code, onError: (_) => -2); // as in _runJoin
      hidden = await showDialog<bool>(
            context: context,
            barrierDismissible: false,
            builder: (_) => _SyncWaitDialog(
                title: 'Sync $tag',
                lead: 'Only the items tagged $tag. Nothing is deleted.',
                qrData: link,
                commandLabel: "Scan with the phone's camera, or on the other device "
                    'choose Sync one tag, type $tag, then Type the code, and enter:',
                command: detail,
                waiting: 'Waiting for the other device...',
                note: 'Keep AIS open until the other device has joined.',
                done: done),
          ) ??
          false;
      r = await fut;
    } catch (_) {
      r = const TagSyncResult(-2, 0, 0, 0);
    } finally {
      _syncBusy = false;
      _keepAwake(false);
    }
    if (!mounted) return;
    // As for the whole-index host: a hidden wait that then failed stays silent.
    if (hidden && r.code < 0) return;
    _tagSyncReport(tag, r, join: false);
  }

  // Joiner by typing: the code dialog for this tag (it asks the off-network
  // question), then the confirm, then the sync. [afterTimeout] is the iOS
  // retry: both questions were answered for this address already.
  Future<void> _tagJoinTyped(String tag,
      {String? url, String? token, bool afterTimeout = false}) async {
    final typed = await askJoinCode(context,
        prefillUrl: url,
        prefillToken: token,
        afterTimeout: afterTimeout,
        isFar: (u) => !(afterTimeout && u == url) && _isFar(u),
        tag: tag);
    if (typed == null || !_canSync || !mounted) return;
    final (u, t) = typed;
    if (u.isEmpty || t.isEmpty) return;
    if (!afterTimeout) {
      final counts = await _tagCountOf(tag);
      if (!mounted || !await _confirmTagJoin(tag, u, counts, typed: true)) return;
    }
    await _runTagJoin(tag, u, t, retryOffered: afterTimeout);
  }

  // Joiner by scanning: ais://tag?host=..&token=..&tag=.., routed by _handleLink.
  // The off-network question first, then the confirm, as on the typed path.
  Future<void> _handleTagLink(String link, void Function() bad) async {
    final l = parseTagLink(link);
    if (l == null) return bad();
    if (_syncBusy) return _tagBusySaid();
    final counts = await _tagCountOf(l.tag);
    if (!mounted) return;
    if (counts == null) return bad();
    if (!await _clearWay()) return;
    final url = 'http://${l.host}';
    if (_isFar(url) && (!await askFarAddress(context, url, tag: l.tag) || !mounted)) {
      return;
    }
    if (!await _confirmTagJoin(l.tag, url, counts)) return;
    await _runTagJoin(l.tag, url, l.token);
  }

  // "Sync one tag?" with this device's counts: true on Sync TAG. [typed]: the
  // tag came from the pane, not from a link.
  Future<bool> _confirmTagJoin(String tag, String url, (int, int)? counts,
      {bool typed = false}) async {
    if (counts == null) {
      ScaffoldMessenger.of(context)
          .showSnackBar(const SnackBar(content: Text(kTagRefused)));
      return false;
    }
    var hostPort = url.replaceFirst(RegExp(r'^https?://'), '');
    if (hostPort.endsWith('/')) hostPort = hostPort.substring(0, hostPort.length - 1);
    return await askTagJoin(context, tag, hostPort, counts.$1, counts.$2,
            typed: typed) &&
        mounted;
  }

  Future<void> _runTagJoin(String tag, String url, String token,
      {bool retryOffered = false}) async {
    if (!_canSync || !mounted) return;
    if (_syncBusy) return _tagBusySaid();
    _flushPendingDeletes(); // commit any in-flight delete BEFORE the sync isolate starts
    _syncBusy = true;
    TagSyncResult r;
    try {
      final fut = _syncTag(tag, token, url: url);
      final done = fut.then((r) => r.code, onError: (_) => -2); // as in _runJoin
      await showDialog<bool>(
        context: context,
        barrierDismissible: false,
        builder: (_) => _SyncWaitDialog(
            title: 'Sync $tag',
            waiting: 'Syncing...',
            note: 'You can hide this; the result is still reported.',
            done: done),
      );
      r = await fut;
    } catch (_) {
      r = const TagSyncResult(-2, 0, 0, 0);
    } finally {
      _syncBusy = false;
    }
    if (!mounted) return;
    _tagSyncReport(tag, r, join: true);
    // The iOS local-network prompt, as in _runJoin: offer the same join once more.
    if (r.code == -2 && Platform.isIOS && !retryOffered && mounted) {
      await _tagJoinTyped(tag, url: url, token: token, afterTimeout: true);
    }
  }

  // The outcome, on either side. No Undo, unlike Import bookmarks: undoing
  // means deleting what arrived, and those deletes would travel at the next
  // whole-index sync and remove the other person's own copies. A tag sync
  // only adds, here and later.
  void _tagSyncReport(String tag, TagSyncResult r, {required bool join}) {
    ScaffoldMessenger.of(context).showSnackBar(
        SnackBar(content: Text(tagSyncReportText(tag, r, join: join))));
    if (r.code >= 0) {
      if (r.arrived + r.tagged > 0) _backupDirty = true; // the keep-a-copy refresh
      _setView(_view);
    }
  }

  // A random 128-bit token as 32 hex chars (the peer must supply the same one).
  String _genToken() {
    final r = Random.secure();
    return List.generate(
        16, (_) => r.nextInt(256).toRadixString(16).padLeft(2, '0')).join();
  }

  // The first port at or after the default that we can actually bind, probed by
  // binding and closing at once: the engine's serve call reports a busy port only
  // AFTER the dialog has shown a QR advertising it. 0 if the whole range is taken.
  Future<int> _freeSyncPort() async {
    for (var p = 8766; p < 8776; p++) {
      try {
        final s = await ServerSocket.bind(InternetAddress.anyIPv4, p);
        await s.close();
        return p;
      } catch (_) {
        // taken: try the next
      }
    }
    return 0;
  }

  // This device's LAN IPv4: prefer a private-range (Wi-Fi/LAN) address over a
  // VPN/cellular one; fall back to the first non-loopback address. Null if none.
  // The Wi-Fi interface by name first (en0 on an iPhone, wlan0 on Android):
  // a phone with cellular data on also carries the carrier's address, often in
  // the private 10/8 range too, and the system lists the interfaces in no
  // promised order. The first iPhone test (2026-10-08) hosted on an address the
  // Android could not reach; this is the likeliest reason.
  Future<String?> _lanIp() async {
    try {
      final ifs = await NetworkInterface.list(
          type: InternetAddressType.IPv4, includeLoopback: false);
      for (final ni in ifs) {
        if (!_wifiName(ni.name)) continue;
        for (final a in ni.addresses) {
          if (!a.isLoopback && _isPrivate(a.address)) return a.address;
        }
      }
      String? fallback;
      for (final ni in ifs) {
        if (_neverLan(ni.name)) continue;
        for (final a in ni.addresses) {
          if (a.isLoopback) continue;
          fallback ??= a.address;
          if (_isPrivate(a.address)) return a.address;
        }
      }
      return fallback;
    } catch (_) {}
    return null;
  }

  // Wi-Fi by interface name: en0 (iPhone), wlan* (Android, Linux), wlp*
  // (Linux predictable names), ap* and swlan* (an Android phone sharing its
  // hotspot), bridge* (an iPhone sharing its hotspot).
  static bool _wifiName(String n) =>
      n == 'en0' ||
      n.startsWith('wlan') ||
      n.startsWith('wlp') ||
      n.startsWith('ap') ||
      n.startsWith('swlan') ||
      n.startsWith('bridge');

  // Never the LAN, whatever address they carry: cellular (pdp_ip, rmnet,
  // ccmni), VPN tunnels (utun, tun, ppp), container and VM bridges (docker,
  // virbr, veth, vEthernet, the WSL trap doc/SYNC.md describes).
  static bool _neverLan(String n) => const [
        'pdp_ip', 'rmnet', 'ccmni', 'utun', 'tun', 'ppp',
        'docker', 'virbr', 'veth', 'vEthernet',
      ].any(n.startsWith);

  // RFC 1918 private ranges (10/8, 172.16/12, 192.168/16) = a LAN/Wi-Fi address.
  static bool _isPrivate(String ip) {
    final p = ip.split('.');
    if (p.length != 4) return false;
    final a = int.tryParse(p[0]) ?? 0, b = int.tryParse(p[1]) ?? 0;
    return a == 10 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b <= 31);
  }

  // Free up space: rewrite the index without the records that were deleted, which is
  // how space comes back and how a document deleted before this app could
  // dispose of it finally leaves the phone. The web GUI has always offered this;
  // the phone, which has no CLI to fall back on, had no way to run it at all.
  Future<void> _cleanUp() async {
    if (_ais == null) return;
    final messenger = ScaffoldMessenger.of(context);
    if (_syncBlocks()) {
      messenger.showSnackBar(const SnackBar(
          content: Text('A sync is running. Try again in a moment.')));
      return;
    }
    var forget = false;
    final go = await showDialog<bool>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: const Text('Free up space'),
        scrollable: true,
        content: Column(mainAxisSize: MainAxisSize.min, children: [
          const Text(
              'Removes what you have already deleted, for good, and frees the '
              'space it still takes. Nothing you can see is touched.'),
          const SizedBox(height: 8),
          StatefulBuilder(
            builder: (_, setBox) => CheckboxListTile(
              contentPadding: EdgeInsets.zero,
              controlAffinity: ListTileControlAffinity.leading,
              title: const Text('Also erase the record of what you deleted'),
              subtitle: const Text('Sync your other devices first, or they may '
                  'bring those items back.'),
              value: forget,
              onChanged: (b) => setBox(() => forget = b ?? false),
            ),
          ),
        ]),
        actions: [
          TextButton(onPressed: () => Navigator.pop(ctx, false), child: const Text('Cancel')),
          FilledButton(onPressed: () => Navigator.pop(ctx, true), child: const Text('Free up space')),
        ],
      ),
    );
    if (go != true || _ais == null) return;
    // Re-check: the dialog was open long enough for a scanned link to start one.
    if (_syncBlocks()) {
      messenger.showSnackBar(const SnackBar(
          content: Text('A sync is running. Try again in a moment.')));
      return;
    }
    _flushPendingDeletes();          // commit any armed delete first, or it is lost
    final ok = _ais!.compact(forget: forget) == 0;
    if (!mounted) return;
    messenger.showSnackBar(SnackBar(
        content: Text(!ok
            ? "Couldn't free up space"
            : forget
                ? 'Space freed, record erased'
                : 'Space freed')));
    if (ok) _setView(_view);         // ids and counts moved: redraw the view
  }

  Future<void> _changeStore() async {
    // A background LAN sync still holds the CURRENT engine handle by address;
    // close()ing (freeing) it below would be a use-after-free in that isolate.
    // Refuse while any sync is in flight, like every other mutating action.
    if (_syncBlocks()) return;
    final ctrl = TextEditingController(text: _dir);
    final picked = await showDialog<String>(
      context: context,
      builder: (ctx) => _OwnedFields(
        owned: [ctrl],
        child: AlertDialog(
          title: const Text('Library'),
          content: TextField(
            controller: ctrl,
            autofocus: true,
            onSubmitted: (v) => Navigator.pop(ctx, v.trim()), // Enter = Open
            decoration: const InputDecoration(hintText: 'full path to a .ais Library folder'),
          ),
          actions: [
            TextButton(onPressed: () => Navigator.pop(ctx), child: const Text('Cancel')),
            FilledButton(onPressed: () => Navigator.pop(ctx, ctrl.text.trim()), child: const Text('Open')),
          ],
        ),
      ),
    );
    if (picked == null || picked.isEmpty || picked == _dir) return;
    final chosen = picked; // non-null from here (a setState closure below can't promote picked)
    // A sync can start while the dialog is open (a scanned deep link arrives off
    // the platform channel, not through the barrier), so re-check before freeing
    // the old handle: the swap would race the sync isolate.
    if (_syncBlocks()) return;
    // Commit any in-flight delete against the CURRENT library BEFORE swapping:
    // its deferred snackbar-close would otherwise fire del(id) on the NEW library and
    // delete an unrelated same-numbered record there.
    _flushPendingDeletes();
    try {
      // Open the new index FIRST, and only then close the old one: a bad path would
      // otherwise throw after close(), leaving _ais on a closed handle.
      Directory(chosen).createSync(recursive: true);
      final next = AisEngine(chosen);
      _ais?.close();
      _ais = next;
      // Desktop: remember the choice the same way `ais --default` does, so the
      // next launch (and the CLI) opens it too. Mobile's index is fixed.
      if (!Platform.isAndroid && !Platform.isIOS) AisIndex.setDefault(chosen);
      setState(() {
        _dir = chosen;
        _project = _loadProject();       // the project is per-index too
        _searchAll = false;
        _resultScope = '';
        _syncFolder = _loadSyncFolder(); // sync-folder is per-index
        _backupTree = _loadBackupTree(); // so is the keep folder
        // Blob content and file-presence are keyed per library.
        _blobCache.clear();
        _notHereCache.clear();
        _results = const [];
        _valueOnly = const {};
        _resultKeys = const {};
        _tl = const [];
        _tlBefore = 0;
        _tlMore = false;
        _tlFrom = '';
        _tlTo = '';
        _recallBefore = 0;
        _recallMore = false;
        _tags = const [];
        _tagsAll = const [];
        _tagsMore = false;
        _view = 'recall';
        _searched = false;
        _textSearch = false;
        _query = '';
        _q.clear();
      });
    } catch (e) {
      setState(() {
        _openFailed = true;
        _status = 'cannot open: $e';
      });
    }
  }

  Future<void> _pickTheme() async {
    final current = themeModeNotifier.value;
    final picked = await showDialog<ThemeMode>(
      context: context,
      builder: (ctx) => SimpleDialog(
        title: const Text('Theme'),
        children: [
          for (final o in const [
            (ThemeMode.system, 'System'),
            (ThemeMode.light, 'Light'),
            (ThemeMode.dark, 'Dark'),
          ])
            ListTile(
              title: Text(o.$2),
              trailing:
                  o.$1 == current ? const Icon(Icons.check) : null,
              onTap: () => Navigator.pop(ctx, o.$1),
            ),
        ],
      ),
    );
    if (picked == null) return;
    themeModeNotifier.value = picked;
    await saveThemeMode(picked);
  }

  // The on-disk format version, from the index's own `version` file (c/store.c
  // writes it). Absent means a legacy index, which the engine treats as 0. Null
  // when no index is open or the file is unreadable.
  int? _indexFormatVersion() {
    if (_dir.isEmpty) return null;
    try {
      final f = File('$_dir/version');
      if (!f.existsSync()) return 0;
      return int.tryParse(f.readAsStringSync().trim());
    } catch (_) {
      return null;
    }
  }

  void _showHelp() => Navigator.of(context).push(
      MaterialPageRoute(
          builder: (_) => HelpPage(open: _openUrl, ios: Platform.isIOS)));

  // App version, the ENGINE version this bundle actually links, and the index
  // format version -- the three numbers a bug report needs, on one copyable line.
  // A Flutter bundle can ship a stale libais; "engine: unknown" means no
  // ais_version() in the loaded library.
  void _showAbout() {
    final messenger = ScaffoldMessenger.of(context);
    final engine = AisIndex.engineVersion() ?? 'unknown';
    final fmt = _indexFormatVersion();
    final items = _ais?.countLive() ?? -1;   // how many items the library holds
    final line = 'AIS $appVersionLabel · engine: $engine'
        '${fmt == null ? '' : ' · index format: v$fmt'}';
    showAboutDialog(
      context: context,
      applicationName: 'AIS',
      applicationVersion: appVersionLabel,
      children: [
        Row(crossAxisAlignment: CrossAxisAlignment.start, children: [
          Expanded(child: SelectableText(line)),
          IconButton(
            icon: const Icon(Icons.copy),
            tooltip: 'Copy version details',
            onPressed: () {
              Clipboard.setData(ClipboardData(text: line));
              messenger.showSnackBar(
                  const SnackBar(content: Text('Version details copied')));
            },
          ),
        ]),
        const SizedBox(height: 8),
        SelectableText(_dir.isEmpty ? 'Library: (default)' : 'Library: $_dir'),
        if (items >= 0) Text('${nItems(items)} in this library'),
        const SizedBox(height: 8),
        const Text('Free software: GPL 2 or later, or MIT.'),
        Wrap(children: [
          TextButton(
              onPressed: () => _openUrl(kSourceUrl),
              child: const Text('Source code')),
          TextButton(
              onPressed: () => _openUrl(kPrivacyUrl),
              child: const Text('Privacy policy')),
        ]),
      ],
    );
  }

  @override
  Widget build(BuildContext context) {
    final cs = Theme.of(context).colorScheme;
    // Ctrl+Shift+S opens Sync & backup from anywhere: a desktop user should not
    // have to hunt an overflow menu for it, and the headless UI test (uitest/run.sh)
    // needs an entry point that does not move when the layout does.
    return CallbackShortcuts(
      bindings: <ShortcutActivator, VoidCallback>{
        const SingleActivator(LogicalKeyboardKey.keyS,
            control: true, shift: true): () {
          if (_ais != null) _syncSheet();
        },
      },
      child: Focus(autofocus: true, child: _buildScaffold(cs)),
    );
  }

  Widget _buildScaffold(ColorScheme cs) {
    return Scaffold(
      body: SafeArea(
        child: Column(children: [
          ClipRect(
            child: BackdropFilter(
              filter: ImageFilter.blur(sigmaX: 14, sigmaY: 14),
              child: Container(
                padding: const EdgeInsets.fromLTRB(16, 12, 16, 12),
                // Translucent surface (not white) so the frosted strip reads in
                // light AND dark; the blur behind it still shows the list.
                color: cs.surface.withValues(alpha: 0.6),
                child: Column(
                  mainAxisSize: MainAxisSize.min,
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: [
                    Row(children: [
                      Text('AIS', style: Theme.of(context).textTheme.titleLarge),
                      const Spacer(),
                      // A SEARCH-result count: off this view it would linger as a
                      // wrong number over the Recent/Tags lists.
                      if (_view == 'recall' && _searched) _resultCount(cs),
                      // Config home for store/sync/theme/help/about. 48dp target.
                      PopupMenuButton<String>(
                        icon: const Icon(Icons.more_vert),
                        tooltip: 'Settings',
                        onSelected: (a) async {
                          switch (a) {
                            case 'store':
                              await _changeStore();
                              break;
                            case 'sync':
                              await _syncSheet();
                              break;
                            case 'links':
                              await _importLinks();
                              break;
                            case 'cleanup':
                              await _cleanUp();
                              break;
                            case 'theme':
                              await _pickTheme();
                              break;
                            case 'help':
                              _showHelp();
                              break;
                            case 'about':
                              _showAbout();
                              break;
                          }
                        },
                        itemBuilder: (_) => [
                          PopupMenuItem(
                            value: 'store',
                            enabled: _ais != null,
                            child: const ListTile(
                              contentPadding: EdgeInsets.zero,
                              leading: Icon(Icons.folder_outlined),
                              title: Text('Change library'),
                            ),
                          ),
                          PopupMenuItem(
                            value: 'sync',
                            enabled: _canSync,
                            // Named "backup" as well as "sync": the badge is the
                            // only place the app admits it never happened.
                            child: ListTile(
                              contentPadding: EdgeInsets.zero,
                              leading: Icon(_lastSync == null
                                  ? Icons.sync_problem
                                  : Icons.sync),
                              title: const Text('Sync & backup'),
                              subtitle: Text(_lastSyncLabel),
                            ),
                          ),
                          PopupMenuItem(
                            value: 'links',
                            enabled: _ais != null,
                            child: const ListTile(
                              contentPadding: EdgeInsets.zero,
                              leading: Icon(Icons.bookmark_add_outlined),
                              title: Text('Import bookmarks'),
                              subtitle: Text(
                                  "Pocket, Instapaper, Raindrop, or a browser's bookmarks file"),
                            ),
                          ),
                          PopupMenuItem(
                            value: 'cleanup',
                            enabled: _ais != null,
                            child: const ListTile(
                              contentPadding: EdgeInsets.zero,
                              leading: Icon(Icons.cleaning_services_outlined),
                              title: Text('Free up space'),
                            ),
                          ),
                          const PopupMenuItem(
                            value: 'theme',
                            child: ListTile(
                              contentPadding: EdgeInsets.zero,
                              leading: Icon(Icons.brightness_6_outlined),
                              title: Text('Theme'),
                            ),
                          ),
                          const PopupMenuItem(
                            value: 'help',
                            child: ListTile(
                              contentPadding: EdgeInsets.zero,
                              leading: Icon(Icons.help_outline),
                              title: Text('Help'),
                            ),
                          ),
                          const PopupMenuItem(
                            value: 'about',
                            child: ListTile(
                              contentPadding: EdgeInsets.zero,
                              leading: Icon(Icons.info_outline),
                              title: Text('About'),
                            ),
                          ),
                        ],
                      ),
                    ]),
                    const SizedBox(height: 8),
                    Row(
                      children: [
                        Expanded(
                          child: TextField(
                            controller: _q,
                            focusNode: _qFocus,
                            // The app opens on the timeline, not search; autofocus
                            // here would pop the soft keyboard on every launch on
                            // mobile. Keep it only on desktop (no soft keyboard).
                            autofocus: !Platform.isAndroid && !Platform.isIOS,
                            autocorrect: false, // tags: a rewritten tag finds nothing
                            enableSuggestions: false,
                            textInputAction: TextInputAction.search,
                            onSubmitted: (_) => _recallLive(),
                            onChanged: (v) {
                              // Debounced live filter: run on the typing pause.
                              _debounce?.cancel();
                              // The Tags view filters its own list as you type.
                              if (_view == 'tags') {
                                setState(() => _tagsTyped = v);
                                return;
                              }
                              if (v.trim().isEmpty) {
                                // cleared: fall back to the hint, don't search
                                setState(() {
                                  _results = const [];
                                  _valueOnly = const {};
                                  _resultKeys = const {};
                                  _searched = false;
                                  _textSearch = false; // cleared query drops the fallback too
                                  _query = '';         // and its paging cursor state
                                  _recallMore = false;
                                  _status = _searchHint;
                                });
                                return;
                              }
                              _debounce = Timer(
                                  const Duration(milliseconds: 280), _recallLive);
                            },
                            decoration: InputDecoration(
                              hintText: _project.isEmpty ? 'type tags to filter' : 'more tags',
                              prefixIcon: _project.isEmpty
                                  ? const Icon(Icons.search)
                                  : _projectChip(cs),
                              filled: true,
                              fillColor: cs.surfaceContainerHighest
                                  .withValues(alpha: 0.85),
                              border: OutlineInputBorder(
                                borderRadius: BorderRadius.circular(28),
                                borderSide: BorderSide.none,
                              ),
                              // mic on mobile so the first tap can request permission
                              suffixIcon:
                                  (_voice ||
                                          widget.voice != null ||
                                          Platform.isAndroid ||
                                          Platform.isIOS)
                                      ? IconButton(
                                          icon: Icon(_listening
                                              ? Icons.mic
                                              : Icons.mic_none),
                                          color: _listening
                                              ? cs.primary
                                              : null,
                                          tooltip: _listening
                                              ? 'Stop listening'
                                              : 'Voice search',
                                          onPressed: _listen)
                                      : null,
                            ),
                          ),
                        ),
                      ],
                    ),
                    // The completion row every tag field gets. Completing re-runs
                    // the search at once: a programmatic controller change never
                    // fires onChanged, so the debounce path above would sit idle.
                    // Not on the Tags view, whose list is already the completions.
                    if (_view != 'tags')
                      TagSuggestRow(
                        controller: _q,
                        focusNode: _qFocus,
                        lookup: _tagMatches,
                        onCompleted: () {
                          _debounce?.cancel();
                          _recallLive();
                        },
                      ),
                    ..._filterRow(),
                  ],
                ),
              ),
            ),
          ),

          Expanded(child: _body(cs)),
        ]),
      ),
      floatingActionButton: _emptyStateOffersAdd
          ? null
          : FloatingActionButton.extended(
              onPressed:
                  (_ais == null && widget.survival == null) ? null : _showAdd,
              icon: const Icon(Icons.add),
              label: const Text('Add'),
            ),
      // The label is "Search"; the internal view key stays 'recall'. Scaffold
      // resizes the body above the soft keyboard but not this slot, so pad it up by
      // the keyboard height (animated); the FAB anchors above the bar and rides up.
      bottomNavigationBar: AnimatedPadding(
        duration: const Duration(milliseconds: 100),
        padding: EdgeInsets.only(bottom: MediaQuery.of(context).viewInsets.bottom),
        child: NavigationBar(
        selectedIndex:
            ['recall', 'timeline', 'tags'].indexOf(_view).clamp(0, 2),
        onDestinationSelected: (i) =>
            _setView(const ['recall', 'timeline', 'tags'][i]),
        destinations: const [
          NavigationDestination(
              icon: Icon(Icons.search_outlined),
              selectedIcon: Icon(Icons.search),
              label: 'Search'),
          NavigationDestination(
              icon: Icon(Icons.schedule_outlined),
              selectedIcon: Icon(Icons.schedule),
              label: 'Recent'),
          NavigationDestination(
              icon: Icon(Icons.label_outline),
              selectedIcon: Icon(Icons.label),
              label: 'Tags'),
        ],
        ),
      ),
    );
  }

  Widget _centerMsg(String msg, ColorScheme cs) => Center(
        child: Padding(
          padding: const EdgeInsets.all(24),
          child: Text(msg, textAlign: TextAlign.center, style: TextStyle(color: cs.onSurfaceVariant)),
        ),
      );

  void _retryOpen() {
    setState(() => _status = 'Loading…');
    _init();
  }

  // Whether the engine can answer for an empty list yet: a spinner while it is
  // still OPENING, the real error + Retry if the open FAILED, null once it is live.
  // Keeps a slow or failed open from reading as "nothing saved yet".
  Widget? _engineGate(ColorScheme cs) {
    if (_ais != null || widget.survival != null || widget.timelineLookup != null) {
      return null;
    }
    if (_openFailed) {
      return Center(
        child: SingleChildScrollView(
          padding: const EdgeInsets.all(24),
          child: Column(
            mainAxisSize: MainAxisSize.min,
            children: [
              Icon(Icons.error_outline, size: 48, color: cs.error),
              const SizedBox(height: 16),
              Text(_status,
                  textAlign: TextAlign.center,
                  style: TextStyle(color: cs.onSurfaceVariant)),
              const SizedBox(height: 20),
              FilledButton.icon(
                onPressed: _retryOpen,
                icon: const Icon(Icons.refresh),
                label: const Text('Retry'),
              ),
            ],
          ),
        ),
      );
    }
    return const Center(
      child: Padding(
        padding: EdgeInsets.all(24),
        child: CircularProgressIndicator(),
      ),
    );
  }

  // Does the body currently show an empty state that carries its own "Add
  // something" button? Then the FAB is a SECOND copy of the same action on the
  // same screen. One Add ever: the two web front ends hide their fab on exactly
  // this condition (c/serve.c, app/app.css), and GUI.md's rule is that a change
  // to one surface is a change to all three.
  bool get _emptyStateOffersAdd {
    if (_ais == null && widget.survival == null && widget.timelineLookup == null) {
      return false;                      // the gate or a status message is showing
    }
    switch (_view) {
      case 'timeline':
        return _tl.isEmpty;
      case 'tags':
        return false;                    // "No tags yet." offers nothing to press
      default:
        // inside a project the empty Search view is a prompt, so the FAB stays
        return _results.isEmpty && !_textSearch && !_searched && _project.isEmpty;
    }
  }

  Widget _body(ColorScheme cs) {
    switch (_view) {
      case 'timeline':
        return _timelineBody(cs);
      case 'tags':
        return _tagsBody(cs);
      default:
        return _recallBody(cs);
    }
  }

  // Commit a still-pending delete for real. Idempotent: only fires if the id is
  // still pending (not undone, not already committed). Input-driven, so it never
  // depends on the snackbar's animated close alone.
  void _commitDelete(int id) {
    _delTimers.remove(id)?.cancel();
    if (_pendingDelete.remove(id) && _ais != null) {
      _backupDirty = true;
      // del() returns false when the engine kept the record (unknown id, or a
      // write error). The row was already hidden, so say it failed and re-sync.
      if (!_ais!.del(id) && mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
            const SnackBar(content: Text("Couldn't delete that item")));
        _setView(_view);
      }
    }
    // A committed delete must not keep offering UNDO: it would only fake-restore
    // a record the engine no longer has. Dismiss its snackbar if it is still up.
    _delSnack.remove(id)?.close();
  }

  // Called before a new delete and before any view re-query, so a "deleted" row
  // cannot resurrect on refresh.
  void _flushPendingDeletes() {
    if (_pendingGroup != null) _commitGroup(wait: true);
    for (final id in _pendingDelete.toList()) {
      _commitDelete(id);
    }
    for (final id in _pendingDone.keys.toList()) {
      _commitDone(id); // an armed Done has the same window and the same exits
    }
  }

  // An action on a whole set: shown as done NOW, with Undo; the engine is
  // touched only when that window closes, as the pages do it.
  void _deferGroup(_GroupOp op) {
    if (_syncBlocks()) return;
    _flushPendingDeletes();
    final messenger = ScaffoldMessenger.of(context);
    _pendingGroup = op;
    _groupFace = op;
    _groupTimer =
        Timer(Duration(milliseconds: op.seconds * 1000 + 500), _commitGroup);
    setState(() {});
    // Shown at once, the queue dropped: the window runs from now, and an
    // earlier toast's Undo must not stand where this one is expected.
    messenger.clearSnackBars();
    final ctl = messenger.showSnackBar(SnackBar(
      content: Text(op.said),
      duration: Duration(seconds: op.seconds),
      action: SnackBarAction(
        label: 'UNDO',
        onPressed: () {
          if (!identical(_pendingGroup, op)) return; // already committed
          _groupTimer?.cancel();
          _groupTimer = null;
          _pendingGroup = null;
          _groupFace = null;
          if (!mounted) return;
          setState(() {});
          op.undone?.call();
        },
      ),
    ));
    _groupSnack = ctl;
    ctl.closed.then((_) {
      if (_groupSnack == ctl) _groupSnack = null;
      if (identical(_pendingGroup, op)) _commitGroup();
    });
  }

  // Send the pending set action to the engine. On a set of thousands it costs
  // seconds, so it runs off the UI isolate with writes held back, as a sync
  // holds them. WAIT is for the callers that cannot return first (the app
  // leaving, a sync about to start): the same call, in place.
  Future<void> _commitGroup({bool wait = false}) async {
    final op = _pendingGroup;
    _groupTimer?.cancel();
    _groupTimer = null;
    if (op == null) return;
    // The isolate must be the only writer. Another one may be running, and a
    // dialog or page above this one may write when it closes (Edit tags asked
    // before it opened): wait for both, the action stays pending meanwhile.
    if (!wait && (_syncBusy || !(ModalRoute.of(context)?.isCurrent ?? true))) {
      _groupTimer = Timer(const Duration(milliseconds: 500), _commitGroup);
      return;
    }
    _pendingGroup = null;
    _groupSnack?.close();
    _groupSnack = null;
    int n;
    if (wait) {
      n = op.now();
    } else {
      _syncBusy = true;
      try {
        n = await op.later();
      } catch (_) {
        n = -1; // the rows must not stay hidden behind a call that never answered
      } finally {
        _syncBusy = false;
      }
    }
    _backupDirty = true;
    op.done(n);
    _groupFace = null;
    // WAIT may be the page's own dispose: no widget work there. The lists
    // already read as done, and the caller re-queries or is leaving.
    if (wait || !mounted) return;
    final problem = op.problem(n);
    if (problem != null) {
      ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text(problem)));
    }
    _setView(_view);
    _runFolderSync(silent: true); // it settled: push it to peers
    _refreshBackupCopy();
  }

  // Remove tag from a Tags row: the items stay.
  void _deferUntag(String key) => _deferGroup(_GroupOp(
        said: "Removed tag '$key'",
        seconds: 5,
        hideTag: key,
        now: () => widget.untagHook?.call(key) ?? _ais?.untag(key) ?? -1,
        later: () async =>
            widget.untagHook?.call(key) ?? await _ais?.untagAsync(key) ?? -1,
        done: (n) {
          if (n < 0) return;
          _retag(key, null);
          if (key == _project) {
            _project = '';
            _storeProject('');
          }
        },
        problem: (n) => n < 0 ? "Couldn't remove that tag" : null,
      ));

  // The Tags lists after a row's tag went (TO null) or took the name TO; a TO
  // that has its own row keeps that row and the old one goes.
  void _retag(String key, String? to) {
    List<TagRow> swap(List<TagRow> l) => [
          for (final t in l)
            if (t.key != key) t else if (to != null) TagRow(to, t.count)
        ];
    _tagsAll = swap(_tagsAll);
    _tags = swap(_tags);
    _tagFilter = null;
  }

  // The loaded row of another tag named as TYPED (case aside), if any.
  TagRow? _tagNamed(String typed, {required String not}) {
    final f = foldKey(typed);
    for (final t in _tagsAll) {
      if (t.key != not && foldKey(t.key) == f) return t;
    }
    return null;
  }

  // Rename tag from a Tags row: ask the new name, then as _deferUntag.
  Future<void> _renameTag(String old) async {
    if (_syncBlocks()) return;
    final to = await showDialog<String>(
        context: context,
        builder: (_) => _RenameTagDialog(
            old: old,
            synonyms: _syn,
            existing: (typed) => _tagNamed(typed, not: old)));
    if (to == null || !mounted) return;
    final joins = _tagNamed(to, not: old) != null;
    final key = foldKey(to);
    _deferGroup(_GroupOp(
      said: 'Renamed $old to $to',
      seconds: 5,
      hideTag: old,
      showAs: joins ? null : key,
      now: () => widget.renameHook?.call(old, to) ?? _ais?.renameTag(old, to) ?? -1,
      later: () async =>
          widget.renameHook?.call(old, to) ?? await _ais?.renameTagAsync(old, to) ?? -1,
      done: (n) {
        if (n < 0) return;
        _retag(old, joins ? null : key);
        if (old == _project) {
          _project = key;
          _storeProject(key);
        }
      },
      problem: (n) => n < 0 ? "Couldn't rename that tag." : null,
    ));
  }

  // Synonyms, from a Tags row or a search for one tag: each change is written at
  // once; the rows or the search, the shared folder and the kept copy follow when
  // the dialog closes.
  Future<void> _synonyms(String tag) async {
    if (_syncBlocks()) return;
    _flushPendingDeletes();
    setState(_loadSyn); // a rename settled by opening this moved the group
    if (_view != 'tags') _tagsAll = widget.tagCloud?.call() ?? _ais?.tags() ?? const [];
    var changed = false;
    await showDialog<void>(
        context: context,
        builder: (_) => _SynonymsDialog(
              tag: tag,
              synonyms: () => _syn,
              count: (typed) => _tagNamed(typed, not: tag)?.count,
              suggest: _tagMatches,
              change: (t, other) {
                final rc = widget.synonymHook?.call(t, other) ??
                    _ais?.setSynonym(t, other) ??
                    -1;
                if (rc >= 0) changed = _backupDirty = true;
                _loadSyn();
                return rc;
              },
            ));
    if (!changed || !mounted) return;
    if (_view == 'recall') {
      _recall();
    } else {
      setState(() {});
    }
    _runFolderSync(silent: true);
    _refreshBackupCopy();
  }

  // Delete all these items, from the results' menu: every item the search
  // matches, counted once before the question, so what is confirmed is what
  // goes. Items found only by their text are not part of it.
  Future<void> _deleteAllShown() async {
    if (_syncBlocks()) return;
    _flushPendingDeletes();
    final sent = _querySent, any = _matchAny, scope = _resultScope;
    final textRows = _valueOnly.isNotEmpty;
    final (ids, others) = widget.matchIds != null
        ? widget.matchIds!(sent, any)
        : _ais == null
            ? (const <int>[], 0)
            : await _ais!.matchIdsAsync(sent,
                orMode: any,
                scope: any ? scope : '',
                named: any ? 0 : queryTagCount(sent, _syn),
                syn: _syn);
    if (!mounted || ids.isEmpty || sent != _querySent) return;
    final n = ids.length;
    final ok = await showDialog<bool>(
        context: context,
        builder: (ctx) => AlertDialog(
              scrollable: true,
              title: Text('Delete ${nItems(n)}?'),
              content: Text(deleteAllBody(
                  n, queryWords(sent, any: any, scope: scope, syn: _syn),
                  others: others,
                  textRows: textRows)),
              actions: [
                TextButton(
                    autofocus: true,
                    onPressed: () => Navigator.pop(ctx, false),
                    child: const Text('Cancel')),
                TextButton(
                    style: TextButton.styleFrom(
                        foregroundColor: Theme.of(ctx).colorScheme.error),
                    onPressed: () => Navigator.pop(ctx, true),
                    child: Text('Delete ${nItems(n)}')),
              ],
            ));
    if (ok != true || !mounted) return;
    final set = ids.toSet();
    _deferGroup(_GroupOp(
      said: 'Deleted ${nItems(n)}',
      seconds: 8,
      ids: set,
      now: () =>
          widget.deleteIdsHook?.call(ids) ??
          ids.where((id) => _ais?.del(id) ?? false).length,
      later: () async =>
          widget.deleteIdsHook?.call(ids) ?? await _ais?.delIdsAsync(ids) ?? 0,
      done: (_) {},
      problem: (went) => deleteAllProblem(went, n),
      undone: _recall,
    ));
    if (identical(_groupFace?.ids, set)) {
      setState(() =>
          _results = _results.where((h) => !set.contains(h.id)).toList());
    }
  }

  // A key edit through the seam the tests inject, else the engine.
  bool _updateKeys(int id, String delta) =>
      widget.updateHook?.call(id, delta) ?? _ais?.update(id, delta) ?? false;

  // Done on a due row: pull it from the Due group NOW, send the detach of its
  // elapsed due keys only when the Undo window lapses. The record keeps its
  // place in its day group; the reload after the commit redraws its tag line.
  void _deferDone(int id, String keys) {
    if (_syncBlocks()) return;
    final delta = elapsedDueKeys(keys, todayLocal()).map((k) => '-$k').join(' ');
    if (delta.isEmpty) return;
    _flushPendingDeletes();
    final messenger = ScaffoldMessenger.of(context);
    final idx = _due.indexWhere((r) => r.id == id);
    final TlRow? row = idx >= 0 ? _due[idx] : null;
    _pendingDone[id] = delta;
    _doneTimers[id] = Timer(const Duration(milliseconds: 4500), () => _commitDone(id));
    setState(() {
      if (row != null) _due = [..._due]..removeAt(idx);
    });
    var undone = false;
    final ctl = messenger.showSnackBar(SnackBar(
      content: const Text('Done'),
      duration: const Duration(seconds: 4),
      action: SnackBarAction(
        label: 'UNDO',
        onPressed: () {
          if (!_pendingDone.containsKey(id)) return;
          undone = true;
          _doneTimers.remove(id)?.cancel();
          _pendingDone.remove(id);
          setState(() {
            if (row != null) {
              final l = [..._due];
              l.insert(idx.clamp(0, l.length), row);
              _due = l;
            }
          });
        },
      ),
    ));
    _doneSnack[id] = ctl;
    ctl.closed.then((_) {
      _doneSnack.remove(id);
      if (undone) return;
      _commitDone(id);
      if (_pendingDelete.isEmpty && _pendingDone.isEmpty && mounted) {
        _setView(_view); // the detach is real: redraw the tag lines
      }
    });
  }

  // Commit a still-pending Done for real. Idempotent, like _commitDelete.
  void _commitDone(int id) {
    _doneTimers.remove(id)?.cancel();
    final delta = _pendingDone.remove(id);
    if (delta != null) {
      _backupDirty = true;
      if (!_updateKeys(id, delta) && mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
            SnackBar(content: Text(tagsUpdateMessage(false))));
        _setView(_view);
      }
    }
    _doneSnack.remove(id)?.close();
  }

  // Later on a due row: the date picker, then one edit that detaches the
  // elapsed due keys and attaches due:YYYY-MM-DD for the chosen day.
  Future<void> _dueLater(int id, String keys) async {
    if (_ais == null && widget.updateHook == null) {
      ScaffoldMessenger.of(context).showSnackBar(const SnackBar(
          content: Text('Still loading. Try again in a moment.')));
      return;
    }
    if (_syncBlocks()) {
      ScaffoldMessenger.of(context).showSnackBar(const SnackBar(
          content: Text('A sync is running. Try again in a moment.')));
      return;
    }
    final old = elapsedDueKeys(keys, todayLocal());
    if (old.isEmpty) return;
    final day = await pickDueDay(context);
    if (day == null || !mounted) return;
    final updated =
        _updateKeys(id, [for (final k in old) '-$k', 'due:${dueDay(day)}'].join(' '));
    if (mounted) {
      ScaffoldMessenger.of(context)
          .showSnackBar(SnackBar(content: Text(tagsUpdateMessage(updated))));
    }
    if (updated) {
      _backupDirty = true;
      _setView(_view); // reloads Recent and the Due group: the row leaves it
    }
  }

  // The standard delete: pull the row from the visible list NOW and offer Undo in
  // a SnackBar; the engine is touched only if that window closes without an Undo
  // tap. The ⋮ "Delete" menu and the detail page route here.
  void _deferDelete(int id) {
    if (_syncBlocks()) {
      if (mounted) _setView(_view); // redraw the rows (nothing was deleted)
      return;
    }
    _flushPendingDeletes(); // a new delete commits any prior still-pending one
    final messenger = ScaffoldMessenger.of(context);
    // Snapshot from whichever list(s) hold the id, so Undo restores it in place.
    final recallIdx = _results.indexWhere((h) => h.id == id);
    final Hit? recallHit = recallIdx >= 0 ? _results[recallIdx] : null;
    final tlIdx = _tl.indexWhere((r) => r.id == id);
    final TlRow? tlRow = tlIdx >= 0 ? _tl[tlIdx] : null;
    if (recallHit == null && tlRow == null) {
      // The id left both loaded lists during an async gap (e.g. an Edit-tags
      // re-query dropped it before Detail -> Delete ran). With no snapshot there
      // is no Undo, so honor the delete outright.
      final ok = _ais?.del(id) ?? false;
      messenger.showSnackBar(SnackBar(
          content: Text(ok ? 'Deleted' : "Couldn't delete that item")));
      return;
    }
    _pendingDelete.add(id);
    // Slightly longer than the snackbar, so UNDO keeps its full window and the
    // commit still happens if the snackbar is dismissed early or never closes.
    _delTimers[id] = Timer(const Duration(milliseconds: 4500), () => _commitDelete(id));
    setState(() {
      // remove EVERY row of that id: a record can appear more than once across pages
      if (recallHit != null) _results = _results.where((h) => h.id != id).toList();
      if (tlRow != null) _tl = [..._tl]..removeAt(tlIdx);
    });
    var undone = false;
    final ctl = messenger.showSnackBar(SnackBar(
      content: const Text('Deleted'),
      duration: const Duration(seconds: 4),
      action: SnackBarAction(
        label: 'UNDO',
        onPressed: () {
          // Guard against an already-committed delete (a later delete or a view
          // change flushed it): UNDO must never fake-restore a gone record.
          if (!_pendingDelete.contains(id)) return;
          undone = true;
          _delTimers.remove(id)?.cancel();
          _pendingDelete.remove(id);
          setState(() {
            if (recallHit != null) {
              final l = [..._results];
              l.insert(recallIdx.clamp(0, l.length), recallHit);
              _results = l;
            }
            if (tlRow != null) {
              final l = [..._tl];
              l.insert(tlIdx.clamp(0, l.length), tlRow);
              _tl = l;
            }
          });
        },
      ),
    ));
    _delSnack[id] = ctl;
    ctl.closed.then((_) {
      _delSnack.remove(id);
      // Closed without an Undo tap: commit (a no-op if already flushed).
      if (undone) return;
      _commitDelete(id);
      // Re-sync the visible view now the delete is real. Guard on _pendingDelete
      // so a re-query can't resurrect a row still inside its own Undo window.
      if (_pendingDelete.isEmpty && mounted) {
        _setView(_view);
        _runFolderSync(silent: true); // the delete settled: push it to peers
        _refreshBackupCopy(); // and drop it from the survival copy
      }
    });
  }

  // The empty / first-run state; its button opens the same Add sheet as the FAB.
  // Scrollable: with the restore action it can outgrow a short viewport
  // (a phone in landscape, the soft keyboard up).
  Widget _emptyState(ColorScheme cs,
          {required IconData icon, required String line}) =>
      Center(
        child: SingleChildScrollView(
          padding: const EdgeInsets.all(32),
          child: Column(
            mainAxisSize: MainAxisSize.min,
            children: [
              Icon(icon, size: 48, color: cs.outline),
              const SizedBox(height: 16),
              Text(line,
                  textAlign: TextAlign.center,
                  style: Theme.of(context)
                      .textTheme
                      .bodyLarge
                      ?.copyWith(color: cs.onSurfaceVariant)),
              const SizedBox(height: 20),
              FilledButton.icon(
                onPressed:
                    (_ais == null && widget.survival == null) ? null : _showAdd,
                icon: const Icon(Icons.add),
                label: const Text('Add something'),
              ),
              // A bookmarks file fills the index in one step, where Add fills
              // it one record at a time.
              const SizedBox(height: 8),
              TextButton.icon(
                onPressed: _ais == null ? null : _importLinks,
                icon: const Icon(Icons.bookmarks_outlined),
                label: const Text('Import bookmarks'),
              ),
              // Mobile: the store is empty, which is exactly what a fresh
              // install looks like. Offer the way back to a kept copy: a folder
              // on Android, an exported file on iOS (no folder picker there,
              // and the index is opted out of iCloud backup).
              if (_mobile) ...[
                const SizedBox(height: 8),
                if (Platform.isIOS)
                  TextButton.icon(
                    onPressed: _importFile,
                    icon: const Icon(Icons.restore),
                    label: const Text('Import a backup file'),
                  )
                else
                  TextButton.icon(
                    onPressed: _restoreFromFolder,
                    icon: const Icon(Icons.restore),
                    label: const Text('Restore from a folder'),
                  ),
              ],
              // A fresh install is where the question "what is this for" is asked.
              TextButton.icon(
                onPressed: _showHelp,
                icon: const Icon(Icons.help_outline),
                label: const Text('How it works'),
              ),
              if (_restoreProblem.isNotEmpty) ...[
                const SizedBox(height: 12),
                Text(_restoreProblem,
                    textAlign: TextAlign.center,
                    style: Theme.of(context)
                        .textTheme
                        .bodyMedium
                        ?.copyWith(color: cs.error)),
              ],
            ],
          ),
        ),
      );

  // Edit a record's tags as chips. Apply sends the minimal +tag/-tag delta.
  Future<void> _editKeys(Hit hit) async {
    if (_ais == null) {
      ScaffoldMessenger.of(context).showSnackBar(const SnackBar(
          content: Text('Still loading. Try again in a moment.')));
      return;
    }
    if (_syncBlocks()) {
      ScaffoldMessenger.of(context).showSnackBar(const SnackBar(
          content: Text('A sync is running. Try again in a moment.')));
      return; // don't write while a sync holds the handle
    }
    final original = _ais!.keysOf(hit.id).split(RegExp(r'\s+'))
        .where((t) => t.isNotEmpty).toList();
    // The dialog owns its fields and pops with the edited list (Apply commits
    // any token still in the field first), or null on Cancel.
    final tags = await showDialog<List<String>>(
      context: context,
      builder: (ctx) => EditTagsDialog(initial: original, suggest: _tagMatches),
    );
    if (tags == null || _ais == null || _syncBlocks()) return;
    final delta = <String>[
      for (final t in original) if (!tags.contains(t)) '-$t',
      for (final t in tags) if (!original.contains(t)) t,
    ].join(' ');
    if (delta.isEmpty) {
      if (mounted) {
        ScaffoldMessenger.of(context)
            .showSnackBar(const SnackBar(content: Text('No changes')));
      }
      return;
    }
    // A NUL or an over-long tag would be silently dropped by the engine.
    final content = contentError(value: '', keys: tags.join(' '));
    if (content != null) {
      if (mounted) {
        ScaffoldMessenger.of(context)
            .showSnackBar(SnackBar(content: Text(content)));
      }
      return;
    }
    // update() is false when the engine rejected the change (unknown or deleted).
    final updated = _ais!.update(hit.id, delta);
    if (mounted) {
      ScaffoldMessenger.of(context)
          .showSnackBar(SnackBar(content: Text(tagsUpdateMessage(updated))));
    }
    if (updated) {
      _backupDirty = true;
      _setView(_view); // refresh whichever view is showing (matches _saveText),
      // not a blind _recall() that no-ops off the recall tab and leaves stale tags
    }
  }

  // The whole text an editor starts from: a document's full body (the list shows
  // a bounded preview), else the value itself. Null, and says why, when the
  // document's file is not here.
  String? _textToEdit(String value) {
    if (!_isBlob(value)) return value;
    final t = _ais?.docRead(value);
    if (t == null) {
      ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('That note is not on this device')));
    }
    return t;
  }

  // Fix a record's value in place: the engine keeps its id and timeline slot,
  // and stores one line or a document as saving does. With [pass] the note is
  // locked, and the new text is locked under the same password. [oldValue] is
  // the STORED string (a blobs/ path, an aisc: marker), the line the engine
  // matches. Returns the new stored value, or null, having said why.
  Future<String?> _saveText(
      int id, String oldValue, String newValue, String? pass) async {
    final messenger = ScaffoldMessenger.of(context);
    String? refuse(String why) {
      messenger.showSnackBar(SnackBar(content: Text(why)));
      return null;
    }

    final hook = widget.saveTextHook;
    if (_ais == null && hook == null) {
      return refuse('Still loading. Try again in a moment.');
    }
    if (_syncBlocks()) return null; // don't write while a sync holds the handle
    if (newValue.trim().isEmpty) return refuse('Type something first.');
    final content = contentError(value: newValue, keys: '', encrypt: pass != null);
    if (content != null) return refuse(content);
    final int rc;
    final String? stored;
    if (hook != null) {
      (rc, stored) = await hook(id, oldValue, newValue, pass);
    } else if (pass != null) {
      // off-isolate on the shared handle, as a locked save in _addSave
      _flushPendingDeletes();
      _syncBusy = true;
      try {
        (rc, stored) = await _ais!.setValueLockedAsync(id, oldValue, newValue, pass);
      } finally {
        _syncBusy = false;
      }
    } else {
      (rc, stored) = _ais!.setValueText(id, oldValue, newValue);
    }
    if (!mounted) return null;
    if (rc != 0) {
      return refuse(switch (rc) {
        -2 => 'An item already holds that text: another one, or this one as another link.',
        -3 => 'A deleted item still holds that text. Run Free up space first.',
        -5 => 'Wrong password. Try again.',
        _ => "Couldn't update the text",
      });
    }
    messenger.showSnackBar(const SnackBar(content: Text('Text updated')));
    _backupDirty = true;
    _setView(_view); // refresh whichever view is showing
    return stored;
  }

  // Ask for the password of a locked ("aisc:") value: its plain text with the
  // password, or null.
  Future<(String, String)?> _unlock(String value) async {
    final reveal = widget.revealHook ?? _ais?.revealAsync; // off the UI isolate
    if (reveal == null) return null;
    return showDialog<(String, String)>(
      context: context,
      builder: (_) => _UnlockDialog(reveal: (pass) => reveal(value, pass)),
    );
  }

  // Unlock from a list row: the text opens on the Details page.
  Future<void> _unlockRow(int id, String v) async {
    final u = await _unlock(v);
    if (u != null && mounted) _openDetail(id, v, unlocked: u);
  }

  // [secret]: a locked note's text, which Android is told not to preview.
  Future<bool> _copyText(String text, {bool secret = false}) async {
    var ok = true;
    try {
      if (secret && defaultTargetPlatform == TargetPlatform.android) {
        await const MethodChannel('ais/screen').invokeMethod<bool>('copySecret', text);
      } else {
        await Clipboard.setData(ClipboardData(text: text));
      }
    } catch (_) {
      ok = false;
    }
    if (mounted) {
      ScaffoldMessenger.of(context)
          .showSnackBar(SnackBar(content: Text(ok ? 'Copied' : "Couldn't copy")));
    }
    return ok;
  }

  // The menu on selected text: the platform's own, but a locked note's Copy and
  // Cut go through _copyText.
  Widget _textMenu(EditableTextState field, {required bool secret}) {
    if (SystemContextMenu.isSupportedByField(field)) {
      return SystemContextMenu.editableText(editableTextState: field);
    }
    if (!secret) return AdaptiveTextSelectionToolbar.editableText(editableTextState: field);
    Future<void> copy(bool cut) async {
      final v = field.textEditingValue, sel = v.selection;
      field.hideToolbar();
      if (!await _copyText(sel.textInside(v.text), secret: true)) return;
      if (!cut || !field.mounted || field.textEditingValue != v) return;
      field.userUpdateTextEditingValue(
          TextEditingValue(
              text: sel.textBefore(v.text) + sel.textAfter(v.text),
              selection: TextSelection.collapsed(offset: sel.start)),
          SelectionChangedCause.toolbar);
    }

    return AdaptiveTextSelectionToolbar.buttonItems(
      anchors: field.contextMenuAnchors,
      buttonItems: [
        for (final b in field.contextMenuButtonItems)
          b.type == ContextMenuButtonType.copy || b.type == ContextMenuButtonType.cut
              ? b.copyWith(onPressed: () => copy(b.type == ContextMenuButtonType.cut))
              : b,
      ],
    );
  }

  // A full-screen page for one record, opened by TAPPING a row: read, unlock and
  // edit in one place (GUI.md, "Editing a note where it is read"). `ts` is the
  // save time when known: timeline rows carry it, recall hits don't. [edit]
  // opens it already editing, and it closes when the edit ends. [unlocked] is a
  // locked note's text and password.
  void _openDetail(int id, String value,
      {String ts = '', bool edit = false, (String, String)? unlocked}) {
    // The page's state, outside the builder: a rebuilt route must not reset it.
    var curValue = value;
    var keys = _ais?.keysOf(id).trim() ?? '';
    var open = unlocked;
    String? orig; // the text the editor started from; null = reading
    var kept = false; // locked by a time limit with unsaved changes, in ctrl
    var saving = false;
    final ctrl = TextEditingController();
    bool startEdit() {
      if (open == null && curValue.startsWith('aisc:')) return false;
      final t = open?.$1 ?? _textToEdit(curValue);
      if (t == null) return false;
      ctrl.value = TextEditingValue(
          text: t, selection: const TextSelection.collapsed(offset: 0));
      orig = t;
      return true;
    }

    if (edit && !startEdit()) {
      ctrl.dispose();
      return;
    }
    Future<bool> unsaved() async {
      while (saving) {
        await Future<void>.delayed(const Duration(milliseconds: 50));
      }
      return kept || (orig != null && ctrl.text != orig);
    }

    Navigator.of(context).push(MaterialPageRoute<void>(
      builder: (routeCtx) {
        return _OwnedFields(
          owned: [ctrl],
          unsaved: unsaved,
          child: StatefulBuilder(
          builder: (ctx, setLocal) {
            void endEdit() => edit || kept
                ? Navigator.of(ctx).pop()
                : setLocal(() => orig = null);
            // A time limit passed (GUI.md): drop the text and the password.
            void lock() {
              if (saving || open == null) return;
              setLocal(() {
                open = null;
                kept = orig != null && ctrl.text != orig;
                orig = kept ? '' : null;
              });
              if (!kept) ctrl.clear();
            }

            Future<void> save() async {
              final text = ctrl.text;
              if (text == orig) return endEdit();
              setLocal(() => saving = true);
              final stored = await _saveText(id, curValue, text, open?.$2);
              if (!ctx.mounted) return;
              setLocal(() {
                saving = false;
                if (stored == null) return; // refused: the text stays to fix
                curValue = stored;
                if (open != null) open = (text, open!.$2);
              });
              if (stored != null) endEdit();
            }

            final cs = Theme.of(ctx).colorScheme;
            final isSecret = curValue.startsWith('aisc:');
            final lockedDoc = curValue.startsWith('aisc:@'); // the CLI's to open
            final away = _notHere(curValue);
            final tagList = keys
                .split(RegExp(r'\s+'))
                .where((t) => t.isNotEmpty)
                .toList();
            // Save time (local): date, plus HH:MM when the ts carries a clock.
            String prettyTs() {
              final dt = ts.isEmpty ? null : DateTime.tryParse(ts)?.toLocal();
              if (dt == null) return '';
              String p2(int n) => n.toString().padLeft(2, '0');
              final d = '${dt.year}-${p2(dt.month)}-${p2(dt.day)}';
              final t =
                  ts.contains('T') ? ' · ${p2(dt.hour)}:${p2(dt.minute)}' : '';
              return '${_fmtDay(d)}$t';
            }

            final when = prettyTs();
            final editing = orig != null && !kept;
            Future<void> unlock() async {
              final u = await _unlock(curValue);
              if (u == null || !ctx.mounted) return;
              setLocal(() {
                open = u;
                if (kept) orig = u.$1; // back to the editor, changes and all
                kept = false;
              });
            }

            return _AutoLock(
              active: open != null,
              typing: ctrl,
              onLock: lock,
              child: PopScope(
              canPop: orig == null,
              // Back or Cancel while editing: an untouched text just closes the
              // editor
              onPopInvokedWithResult: (didPop, _) async {
                if (didPop || saving) return;
                if ((kept || ctrl.text != orig) && !await _confirmDiscard(ctx)) {
                  return;
                }
                if (ctx.mounted && orig != null) endEdit();
              },
              child: Scaffold(
              appBar: editing
                  ? AppBar(
                      leadingWidth: 96,
                      leading: TextButton(
                          onPressed:
                              saving ? null : () => Navigator.maybePop(ctx),
                          child: const Text('Cancel')),
                      title: const Text('Edit text'),
                      centerTitle: true,
                      actions: [
                        TextButton(
                            onPressed: saving ? null : save,
                            child: const Text('Save')),
                        const SizedBox(width: 8),
                      ],
                    )
                  : AppBar(
                title: const Text('Details'),
                actions: [
                  if (!away && (!isSecret || open != null))
                    IconButton(
                      icon: const Icon(Icons.edit_outlined),
                      tooltip: 'Edit text',
                      onPressed: () => setLocal(startEdit),
                    ),
                  if (!isSecret || open != null)
                    IconButton(
                      icon: const Icon(Icons.copy_outlined),
                      tooltip: 'Copy',
                      onPressed: () => _copyText(open?.$1 ?? _display(curValue),
                          secret: open != null),
                    ),
                  // sharing ciphertext / a missing blob is useless; gate like the row
                  if (!away && (!isSecret || open != null))
                    IconButton(
                      icon: const Icon(Icons.share_outlined),
                      tooltip: 'Share',
                      onPressed: () => _share(open?.$1 ?? _display(curValue)),
                    ),
                  if (!kept) PopupMenuButton<String>(
                    icon: const Icon(Icons.more_vert),
                    tooltip: 'More',
                    onSelected: (a) async {
                      if (a == 'tags') {
                        await _editKeys(Hit(id, curValue));
                        setLocal(() => keys = _ais?.keysOf(id).trim() ?? '');
                      } else if (a == 'delete') {
                        Navigator.of(ctx).pop(); // back to the list first…
                        _deferDelete(id); // …then remove it with an Undo snackbar
                      }
                    },
                    itemBuilder: (_) => [
                      const PopupMenuItem(value: 'tags', child: Text('Edit tags')),
                      const PopupMenuItem(value: 'delete', child: Text('Delete')),
                    ],
                  ),
                ],
              ),
              body: ListView(
                padding: const EdgeInsets.all(20),
                children: [
                  // Encrypted and away rows keep their treatment from the list.
                  if (editing)
                    TextField(
                      controller: ctrl,
                      autofocus: true,
                      readOnly: saving,
                      // a locked note's text stays out of the keyboard's learning
                      autocorrect: open == null,
                      enableSuggestions: open == null,
                      enableIMEPersonalizedLearning: open == null,
                      // nor to an autofill service, nor its dashes and quotes changed
                      autofillHints: open == null ? const <String>[] : null,
                      smartDashesType: open == null ? null : SmartDashesType.disabled,
                      smartQuotesType: open == null ? null : SmartQuotesType.disabled,
                      contextMenuBuilder: (_, f) =>
                          _textMenu(f, secret: open != null),
                      keyboardType: TextInputType.multiline,
                      maxLines: null,
                      style: Theme.of(ctx).textTheme.titleMedium,
                      decoration:
                          const InputDecoration(border: OutlineInputBorder()),
                    )
                  else if (open != null)
                    SelectableText(open!.$1,
                        contextMenuBuilder: (_, f) => _textMenu(f, secret: true),
                        style: Theme.of(ctx).textTheme.titleMedium)
                  else if (isSecret) ...[
                    Row(children: [
                      Icon(Icons.lock_outline, size: 18, color: cs.outline),
                      const SizedBox(width: 8),
                      Expanded(
                        child: Text(
                            lockedDoc
                                ? 'locked document. Open it with ais in a terminal.'
                                : kept
                                    ? 'locked, unsaved changes kept'
                                    : 'locked',
                            style: TextStyle(color: cs.onSurfaceVariant)),
                      ),
                    ]),
                    if (!lockedDoc)
                      Align(
                        alignment: AlignmentDirectional.centerStart,
                        child: Padding(
                          padding: const EdgeInsets.only(top: 12),
                          child: FilledButton.tonalIcon(
                              onPressed: unlock,
                              icon: const Icon(Icons.lock_open),
                              label: const Text('Unlock')),
                        ),
                      ),
                  ]
                  else
                    Row(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      children: [
                        Expanded(
                          child: DefaultTextStyle.merge(
                            style: Theme.of(ctx).textTheme.titleMedium,
                            child: _valueLabel(curValue, cs),
                          ),
                        ),
                        if (away) _notHereBadge(cs),
                      ],
                    ),
                  const SizedBox(height: 24),
                  Text('Tags',
                      style: Theme.of(ctx)
                          .textTheme
                          .labelMedium
                          ?.copyWith(color: cs.primary)),
                  const SizedBox(height: 8),
                  if (tagList.isEmpty)
                    Text('(no tags)', style: TextStyle(color: cs.onSurfaceVariant))
                  else
                    Wrap(
                      spacing: 6,
                      runSpacing: 4,
                      children: [
                        for (final t in tagList)
                          ActionChip(
                            label: Text(t),
                            // it leaves the page, and an open edit with it
                            onPressed: orig != null ? null : () {
                              Navigator.of(ctx).pop();
                              _q.text = t;
                              _setView('recall');
                            },
                          ),
                      ],
                    ),
                  if (when.isNotEmpty) ...[
                    const SizedBox(height: 24),
                    Text('Saved',
                        style: Theme.of(ctx)
                            .textTheme
                            .labelMedium
                            ?.copyWith(color: cs.primary)),
                    const SizedBox(height: 4),
                    Text(when,
                        style: Theme.of(ctx)
                            .textTheme
                            .bodyMedium
                            ?.copyWith(color: cs.onSurfaceVariant)),
                  ],
                ],
              ),
              ),
              ),
            );
          },
          ),
        );
      },
    ));
  }

  Future<bool> _confirmDiscard(BuildContext ctx) async =>
      await showDialog<bool>(
        context: ctx,
        builder: (d) => AlertDialog(
          title: const Text('Discard your changes?'),
          actions: [
            TextButton(
                onPressed: () => Navigator.pop(d, false),
                child: const Text('Cancel')),
            FilledButton(
                onPressed: () => Navigator.pop(d, true),
                child: const Text('Discard')),
          ],
        ),
      ) ==
      true;

  Widget _recallBody(ColorScheme cs) {
    if (_results.isEmpty) {
      // Text fallback already ran (via explicit tap) and also found nothing.
      if (_textSearch) return _centerMsg('No text match either.', cs);
      // Key search found nothing: the only place the full-text fallback is offered.
      if (_searched && _query.isNotEmpty) return _noTagMatch(cs);
      if (_searched) return _centerMsg('No results for "$_query"', cs);
      // First-run: an error keeps its plain message, a healthy engine the empty
      // state; inside a project, the prompt that names it.
      if (_ais == null && widget.survival == null && widget.timelineLookup == null) {
        return _centerMsg(_status, cs);
      }
      if (_project.isNotEmpty) return _centerMsg(_searchHint, cs);
      assert(_emptyStateOffersAdd);   // the FAB stands down on exactly this branch
      return _emptyState(cs,
          icon: Icons.note_add_outlined,
          line: 'Save a link, a note, or a fact, then find it later by its tags.');
    }
    // find() results reuse the recall row builder; the header above the list is the
    // only thing marking them as TEXT matches rather than tag matches.
    // A key search lays out [tag rows][footer][separator][value rows]: the value
    // section is always the tail of _results (see _recall/_loadMoreRecall), so
    // its start is the first row whose id sits in _valueOnly.
    final vFrom = _results.indexWhere((h) => _valueOnly.contains(h.id));
    final tagCount = vFrom >= 0 ? vFrom : _results.length;
    final head = tagCount + (_recallMore ? 1 : 0);
    final total = head + (vFrom >= 0 ? 1 + _results.length - tagCount : 0);
    final scoped = _resultScope.isNotEmpty;   // the scope line closes the list
    final list = NotificationListener<ScrollNotification>(
      onNotification: (n) {
        if (_recallMore && _nearBottom(n)) _loadMoreRecall();
        return false;
      },
      child: ListView.separated(
      padding: const EdgeInsets.only(bottom: 88),
      itemCount: total + (scoped ? 1 : 0),
      separatorBuilder: (_, __) => const Divider(height: 1, indent: 16, endIndent: 16),
      itemBuilder: (_, i) {
        if (scoped && i == total) return _scopeFooter(cs);
        if (i < tagCount) return _resultRow(_results[i], cs);
        if (_recallMore && i == tagCount) return _loadingFooter();
        if (i == head) return _valueMatchSeparator(cs);
        return _resultRow(_results[i - head - 1 + tagCount], cs);
      },
    ),
    );
    if (_textSearch) {
      return Column(children: [_textMatchHeader(cs), Expanded(child: list)]);
    }
    final also = otherSynonyms(_syn, _query.split(' '));
    if (also.isNotEmpty && tagCount > 0) {
      return Column(children: [
        Padding(
          padding: const EdgeInsets.fromLTRB(16, 4, 16, 8),
          child: Text('Also the items tagged ${also.join(', ')}.',
              textAlign: TextAlign.center,
              style: Theme.of(context)
                  .textTheme
                  .bodySmall
                  ?.copyWith(color: cs.onSurfaceVariant)),
        ),
        Expanded(child: list),
      ]);
    }
    return list;
  }

  // ONE row builder for every recall/find hit, whichever section it sits in:
  // a second copy is how the sections would drift apart.
  Widget _resultRow(Hit hit, ColorScheme cs) {
    final v = hit.value;
    final isSecret = v.startsWith('aisc:');
    final away = _notHere(v);
    return ListTile(
      key: ValueKey(hit.id),
      // Primary path: tap the row for its detail/edit page.
      onTap: () => _openDetail(hit.id, v),
      visualDensity: const VisualDensity(vertical: -1),
      minVerticalPadding: 10,
      contentPadding: const EdgeInsets.symmetric(horizontal: 16),
      title: Row(mainAxisSize: MainAxisSize.min, children: [
        Flexible(
          child: isSecret
              ? Row(mainAxisSize: MainAxisSize.min, children: [
                  Icon(Icons.lock_outline, size: 16, color: cs.outline),
                  const SizedBox(width: 6),
                  Text(v.startsWith('aisc:@') ? 'locked document' : 'locked',
                      style: TextStyle(color: cs.onSurfaceVariant)),
                ])
              : _rowLabel(v, cs),
        ),
        if (away) _notHereBadge(cs),
      ]),
      // The record's tags (fetched once when results loaded), plus a note when
      // it holds links this row does not show: deleting removes the WHOLE record.
      subtitle: Text(
        ((_resultKeys[hit.id]?.isNotEmpty ?? false)
                ? _metaKeys(_resultKeys[hit.id]!)
                : '(no tags)') +
            ((_resultExtra[hit.id] ?? 0) > 0
                ? '  ·  +${_resultExtra[hit.id]} more link'
                    '${_resultExtra[hit.id] == 1 ? '' : 's'}'
                : ''),
        style: Theme.of(context)
            .textTheme
            .bodySmall
            ?.copyWith(color: cs.onSurfaceVariant),
      ),
      trailing: Row(
        mainAxisSize: MainAxisSize.min,
        children: [
          if (isSecret && !v.startsWith('aisc:@'))
            IconButton(
              icon: const Icon(Icons.lock_open),
              tooltip: 'Unlock',
              onPressed: () => _unlockRow(hit.id, v),
            ),
          PopupMenuButton<String>(
            icon: const Icon(Icons.more_vert),
            tooltip: 'More',
            onSelected: (a) {
              if (a == 'copy') {
                _copyText(_display(v));
              } else if (a == 'share') {
                _share(_display(v));
              } else if (a == 'value') {
                _openDetail(hit.id, v, edit: true);
              } else if (a == 'done') {
                _deferDone(hit.id, _resultKeys[hit.id] ?? '');
              } else if (a == 'later') {
                _dueLater(hit.id, _resultKeys[hit.id] ?? '');
              } else if (a == 'edit') {
                _editKeys(hit);
              } else if (a == 'delete') {
                _deferDelete(hit.id);
              }
            },
            itemBuilder: (_) => [
              if (!isSecret) const PopupMenuItem(value: 'copy', child: Text('Copy')),
              // sharing ciphertext / a missing blob is useless; gate like Edit text
              if (!isSecret && !away)
                const PopupMenuItem(value: 'share', child: Text('Share')),
              // plain and document rows edit as text; encrypted/away rows omit this
              if (!isSecret && !away)
                const PopupMenuItem(value: 'value', child: Text('Edit text')),
              // a row with an elapsed due key: detach it, or re-date it
              if (elapsedDueKeys(_resultKeys[hit.id] ?? '', todayLocal()).isNotEmpty) ...[
                const PopupMenuItem(value: 'done', child: Text('Done')),
                const PopupMenuItem(value: 'later', child: Text('Later')),
              ],
              const PopupMenuItem(value: 'edit', child: Text('Edit tags')),
              const PopupMenuItem(value: 'delete', child: Text('Delete')),
            ],
          ),
        ],
      ),
    );
  }

  // The trailing row of a paged list while the next keyset page loads. Kept tiny
  // so it reads as "more coming", not as a blocking state.
  Widget _loadingFooter() => const Padding(
        padding: EdgeInsets.symmetric(vertical: 16),
        child: Center(
          child: SizedBox(
            width: 20,
            height: 20,
            child: CircularProgressIndicator(strokeWidth: 2),
          ),
        ),
      );

  // The empty key-search state: neither a tag nor note text matched (the label
  // names only tags), plus the full-text fallback as a quiet TextButton.
  Widget _noTagMatch(ColorScheme cs) => Center(
        child: Padding(
          padding: const EdgeInsets.all(24),
          child: Column(
            mainAxisSize: MainAxisSize.min,
            children: [
              Text(
                  _resultScope.isEmpty
                      ? 'No tag match for "$_query".'
                      : 'No results for "$_query" in $_resultScope.',
                  textAlign: TextAlign.center,
                  style: Theme.of(context)
                      .textTheme
                      .bodyLarge
                      ?.copyWith(color: cs.onSurfaceVariant)),
              const SizedBox(height: 12),
              TextButton.icon(
                onPressed: _findText,
                icon: const Icon(Icons.search, size: 18),
                label: const Text('Search note text instead'),
              ),
              if (_resultScope.isNotEmpty) _scopeFooter(cs),
            ],
          ),
        ),
      );

  // The one separator inside a key search's list: every row below it matched
  // the query in its VALUE text, not by tag.
  Widget _valueMatchSeparator(ColorScheme cs) => Padding(
        padding: const EdgeInsets.fromLTRB(16, 12, 16, 4),
        child: Row(children: [
          Icon(Icons.notes, size: 14, color: cs.onSurfaceVariant),
          const SizedBox(width: 6),
          Expanded(
            child: Text('Found in the text',
                style: Theme.of(context)
                    .textTheme
                    .bodySmall
                    ?.copyWith(color: cs.onSurfaceVariant)),
          ),
        ]),
      );

  // A quiet marker above find() results: note-TEXT matches, not tag matches.
  // The search's count in the top bar. From two tag matches up it opens the
  // menu that acts on the whole search; the arrow says so.
  Widget _resultCount(ColorScheme cs) {
    final count = Text(
      '${_results.length} result${_results.length == 1 ? '' : 's'}',
      style: Theme.of(context)
          .textTheme
          .bodySmall
          ?.copyWith(color: cs.onSurfaceVariant),
    );
    final tagRows = _results.length - _valueOnly.length;
    if (_textSearch || tagRows < 2) return count;
    return PopupMenuButton<String>(
      tooltip: 'Actions for these results',
      onSelected: (a) => a == 'synonyms' ? _synonyms(_query) : _deleteAllShown(),
      itemBuilder: (_) => [
        if (renameCheck('', _query) == RenameCheck.ok)
          PopupMenuItem(value: 'synonyms', child: Text('Synonyms of $_query')),
        PopupMenuItem(
            value: 'delete-all',
            child: Text('Delete all these items',
                style: TextStyle(color: cs.error))),
      ],
      child: ConstrainedBox(
        constraints: const BoxConstraints(minHeight: 48),
        child: Row(mainAxisSize: MainAxisSize.min, children: [
          count,
          Icon(Icons.arrow_drop_down, size: 18, color: cs.onSurfaceVariant),
        ]),
      ),
    );
  }

  Widget _textMatchHeader(ColorScheme cs) => Padding(
        padding: const EdgeInsets.fromLTRB(16, 8, 16, 4),
        child: Row(children: [
          Icon(Icons.search, size: 14, color: cs.onSurfaceVariant),
          const SizedBox(width: 6),
          Expanded(
            child: Text('Text matches for "$_query"',
                style: Theme.of(context)
                    .textTheme
                    .bodySmall
                    ?.copyWith(color: cs.onSurfaceVariant)),
          ),
        ]),
      );

  // Infinite scroll: true within 600px of the bottom, so the next keyset page
  // should be fetched. One threshold for every list (recall / timeline / tags).
  bool _nearBottom(ScrollNotification n) =>
      n.metrics.axis == Axis.vertical &&
      n.metrics.pixels >= n.metrics.maxScrollExtent - 600;

  // Page on with the cursor: the rows that come after the last one we hold.
  void _loadMoreTimeline() {
    if (_ais == null) return;
    final page = _ais!.timeline(
        before: _tlBefore, count: _tlPage, from: _tlFrom, to: _tlTo, key: _project);
    setState(() {
      _tl = [..._tl, ...page.where((r) => !_hiddenId(r.id))];
      if (page.isNotEmpty) _tlBefore = page.last.id;
      _tlMore = page.length == _tlPage;
    });
  }

  // The filters that act on the current view, one row of 34dp chips 16dp under
  // the search bar. Any tag on Search only. Date on Recent only: a recall hit
  // carries no timestamp, so a range has nothing to filter there. Tags has none.
  List<Widget> _filterRow() {
    final chips = <Widget>[
      if (_view == 'recall')
        FilterChip(
          label: const Text('Any tag'),
          tooltip: 'Match any tag',
          selected: _matchAny,
          onSelected: _setMatchAny,
          padding: _chipPadding,
          labelPadding: _chipLabelPadding,
          visualDensity: _chipDensity,
        ),
      if (_view == 'timeline') _dateChip(),
    ];
    if (chips.isEmpty) return const [];
    // 9 here plus the 7 the chip's 48dp tap target adds above its face.
    return [const SizedBox(height: 9), Wrap(spacing: 8, children: chips)];
  }

  // Material 3's chip face is 38dp; this padding floors it at 34, the least
  // that keeps the 48dp tap target both platforms ask for.
  static const _chipPadding = EdgeInsets.symmetric(horizontal: 8, vertical: 6);
  static const _chipLabelPadding = EdgeInsets.symmetric(horizontal: 8);
  static const _chipDensity = VisualDensity.standard;

  Widget _dateChip() {
    final on = _tlFrom.isNotEmpty && _tlTo.isNotEmpty;
    return FilterChip(
      label: Text(on ? dateRangeLabel(_tlFrom, _tlTo) : 'Date'),
      selected: on,
      showCheckmark: false,
      onSelected: (_) => _pickRange(),
      onDeleted: on ? _clearRange : null,
      deleteIcon: const Icon(Icons.clear, size: 18),
      deleteButtonTooltipMessage: 'Clear the dates',
      padding: _chipPadding,
      labelPadding: _chipLabelPadding,
      visualDensity: _chipDensity,
    );
  }

  // Timeline: newest save time first, grouped by day.
  Widget _timelineBody(ColorScheme cs) {
    // Opening or open-failed must not read as an empty timeline.
    final gate = _engineGate(cs);
    if (gate != null) return gate;
    if (_tl.isEmpty && _due.isEmpty) {
      assert(_emptyStateOffersAdd);   // the FAB stands down on exactly this branch
      return _emptyState(cs,
          icon: Icons.note_add_outlined,
          line: 'Nothing saved yet. Add your first note or link.');
    }
    final items = <Widget>[];
    // The Due group first: the same header and rows as a day, no tint. Its
    // records keep their place in their day groups below.
    if (_due.isNotEmpty) {
      items.add(_dayHeader('Due', cs));
      final shown = _dueAll ? _due : _due.take(_dueShow).toList();
      for (final r in shown) {
        items.add(_tlTile(r, cs, key: ValueKey('due-${r.id}')));
      }
      if (!_dueAll && _due.length > _dueShow) {
        items.add(Padding(
          padding: const EdgeInsets.fromLTRB(16, 0, 16, 4),
          child: Align(
            alignment: Alignment.centerLeft,
            child: TextButton(
              onPressed: () => setState(() => _dueAll = true),
              child: Text('${_due.length - _dueShow} more due'),
            ),
          ),
        ));
      }
    }
    String? day;
    String p2(int n) => n.toString().padLeft(2, '0');
    for (final r in _tl) {
      // engine stores UTC ('…Z'); show local. An old local ts (no Z) parses as local.
      final dt = r.ts.isEmpty ? null : DateTime.tryParse(r.ts)?.toLocal();
      final d = dt == null ? '' : '${dt.year}-${p2(dt.month)}-${p2(dt.day)}';
      if (d != day) {
        day = d;
        items.add(_dayHeader(d.isEmpty ? '(undated)' : _fmtDay(d), cs));
      }
      items.add(_tlTile(r, cs, key: ValueKey(r.id)));
    }
    if (_tlMore) {
      // Infinite scroll pages this in; the button stays as an explicit fallback.
      items.add(Padding(
        padding: const EdgeInsets.fromLTRB(16, 8, 16, 8),
        child: Center(
          child: OutlinedButton(
            onPressed: _loadMoreTimeline,
            child: const Text('Load more'),
          ),
        ),
      ));
    }
    // builder so only the on-screen rows of a large loaded range mount.
    return NotificationListener<ScrollNotification>(
      onNotification: (n) {
        if (_tlMore && _nearBottom(n)) _loadMoreTimeline();
        return false;
      },
      child: ListView.builder(
        padding: const EdgeInsets.only(bottom: 88),
        itemCount: items.length,
        itemBuilder: (_, i) => items[i],
      ),
    );
  }

  // A group header in Recent: a day, or "Due".
  Widget _dayHeader(String text, ColorScheme cs) => Padding(
        padding: const EdgeInsets.fromLTRB(16, 18, 16, 4),
        child: Text(text,
            style: Theme.of(context)
                .textTheme
                .titleSmall
                ?.copyWith(color: cs.onSurface)),
      );

  // ONE row builder for every Recent row, in a day group or the Due group.
  Widget _tlTile(TlRow r, ColorScheme cs, {required Key key}) {
    String p2(int n) => n.toString().padLeft(2, '0');
    final dt = r.ts.isEmpty ? null : DateTime.tryParse(r.ts)?.toLocal();
    final time = (dt != null && r.ts.contains('T')) ? '${p2(dt.hour)}:${p2(dt.minute)}' : '';
    final kk = r.keys.isEmpty ? '(no tags)' : _metaKeys(r.keys);
    final due = elapsedDueKeys(r.keys, todayLocal()).isNotEmpty;
    return ListTile(
      key: key,
      // Tap opens the detail/edit page; carry the ts so it can show the save time.
      onTap: () => _openDetail(r.id, r.value, ts: r.ts),
      visualDensity: const VisualDensity(vertical: -1),
      minVerticalPadding: 10,
      contentPadding: const EdgeInsets.symmetric(horizontal: 16),
      title: Row(mainAxisSize: MainAxisSize.min, children: [
        Flexible(
          child: r.value.startsWith('aisc:')
              ? Row(mainAxisSize: MainAxisSize.min, children: [
                  Icon(Icons.lock_outline, size: 16, color: cs.outline),
                  const SizedBox(width: 6),
                  Text(r.value.startsWith('aisc:@') ? 'locked document' : 'locked',
                      style: TextStyle(color: cs.onSurfaceVariant)),
                ])
              : _rowLabel(r.value, cs),
        ),
        if (_notHere(r.value)) _notHereBadge(cs),
      ]),
      subtitle: Text([if (time.isNotEmpty) time, if (kk.isNotEmpty) kk].join(' · '),
          style: Theme.of(context)
              .textTheme
              .bodySmall
              ?.copyWith(color: cs.onSurfaceVariant)),
      // The recall rows' overflow, so a keyless add stays actionable here too.
      trailing: PopupMenuButton<String>(
        icon: const Icon(Icons.more_vert),
        tooltip: 'More',
        onSelected: (a) {
          final hit = Hit(r.id, r.value);
          if (a == 'copy') {
            _copyText(_display(r.value));
          } else if (a == 'share') {
            _share(_display(r.value));
          } else if (a == 'value') {
            _openDetail(r.id, r.value, ts: r.ts, edit: true);
          } else if (a == 'done') {
            _deferDone(r.id, r.keys);
          } else if (a == 'later') {
            _dueLater(r.id, r.keys);
          } else if (a == 'edit') {
            _editKeys(hit);
          } else if (a == 'delete') {
            _deferDelete(r.id);
          }
        },
        itemBuilder: (_) => [
          if (!r.value.startsWith('aisc:'))
            const PopupMenuItem(value: 'copy', child: Text('Copy')),
          // sharing ciphertext / a missing blob is useless; gate like Edit text
          if (!r.value.startsWith('aisc:') && !_notHere(r.value))
            const PopupMenuItem(value: 'share', child: Text('Share')),
          // plain and document rows edit as text; encrypted/away rows omit this
          if (!r.value.startsWith('aisc:') && !_notHere(r.value))
            const PopupMenuItem(value: 'value', child: Text('Edit text')),
          // a row with an elapsed due key: detach it, or re-date it
          if (due) const PopupMenuItem(value: 'done', child: Text('Done')),
          if (due) const PopupMenuItem(value: 'later', child: Text('Later')),
          const PopupMenuItem(value: 'edit', child: Text('Edit tags')),
          const PopupMenuItem(value: 'delete', child: Text('Delete')),
        ],
      ),
    );
  }

  // The Tags view's list for the text in the search field: tags starting with
  // it, case-insensitive, from the whole loaded cloud (_tagsAll), not only the
  // rows shown. Cached per text: build runs on every keystroke and scroll.
  (String, List<TagRow>)? _tagFilter;
  String _tagsTyped = ''; // what was typed while ON the Tags view
  List<TagRow> _filteredTags(String text) {
    final p = foldKey(text.trim());
    final cached = _tagFilter;
    if (cached != null && cached.$1 == p) return cached.$2;
    final out = _tagsAll
        .where((t) =>
            t.key.startsWith(p) || synonymsOf(_syn, t.key).any((o) => o.startsWith(p)))
        .toList();
    _tagFilter = (p, out);
    return out;
  }

  // A name in a line of several keeps its place whatever way its letters run.
  static String _isolate(String tag) => '\u2068$tag\u2069';

  // Tags: every key with its count, busiest first; tap a key to recall it.
  // Text typed here narrows the list by prefix.
  Widget _tagsBody(ColorScheme cs) {
    final filtering = _tagsTyped.trim().isNotEmpty;
    var tags = filtering ? _filteredTags(_tagsTyped) : _tags;
    final more = !filtering && _tagsMore;
    // The active project's row comes first, tinted; this is where projects are
    // switched, so the list stays whole. A project beyond the shown rows is
    // listed without its count.
    if (_project.isNotEmpty && !filtering) {
      final i = tags.indexWhere((t) => t.key == _project);
      tags = [
        i >= 0 ? tags[i] : TagRow(_project, -1),
        ...tags.where((t) => t.key != _project),
      ];
    }
    // A row inside its Undo window reads as done: gone, or under its new
    // name. After the pin, so the project's own row follows the same rule.
    final face = _groupFace;
    if (face?.hideTag != null) {
      tags = [
        for (final t in tags)
          if (t.key != face!.hideTag)
            t
          else if (face.showAs != null)
            TagRow(face.showAs!, t.count)
      ];
    }
    if (tags.isEmpty) {
      return _centerMsg(
          filtering ? 'No tag starts with "${_tagsTyped.trim()}".' : 'No tags yet.',
          cs);
    }
    return NotificationListener<ScrollNotification>(
      onNotification: (n) {
        if (more && _nearBottom(n)) _loadMoreTags();
        return false;
      },
      child: ListView.builder(
        padding: const EdgeInsets.only(bottom: 88),
        itemCount: tags.length + (more ? 1 : 0),
        itemBuilder: (_, i) {
          if (i >= tags.length) return _loadingFooter();
          final t = tags[i];
          final isProject = t.key == _project;
          // a rename inside its Undo window: the engine has the old name still
          final others = synonymsOf(_syn,
              t.key == _groupFace?.showAs ? _groupFace!.hideTag! : t.key);
          return ListTile(
            // One-line rows at 56dp whatever the platform's density default;
            // a long tag with synonyms takes a second line.
            visualDensity: VisualDensity.standard,
            minTileHeight: 56,
            tileColor: isProject ? cs.primaryContainer : null,
            leading: Icon(isProject ? Icons.label : Icons.label_outline,
                color: isProject ? cs.onPrimaryContainer : cs.onSurfaceVariant),
            title: Text.rich(
                TextSpan(text: others.isEmpty ? t.key : _isolate(t.key), children: [
                  if (others.isNotEmpty)
                    TextSpan(
                        text: '  = ${others.map(_isolate).join(', ')}',
                        style: Theme.of(context).textTheme.bodyMedium?.copyWith(
                            color: isProject
                                ? cs.onPrimaryContainer
                                : cs.onSurfaceVariant)),
                ]),
                maxLines: others.isEmpty ? 1 : 2,
                overflow: TextOverflow.ellipsis,
                style: isProject
                    ? TextStyle(
                        fontWeight: FontWeight.w600, color: cs.onPrimaryContainer)
                    : null),
            trailing: Row(mainAxisSize: MainAxisSize.min, children: [
              Text(t.count < 0 ? '' : '${t.count}',
                  textAlign: TextAlign.right,
                  style: Theme.of(context)
                      .textTheme
                      .labelLarge
                      ?.copyWith(color: cs.onSurfaceVariant)),
              // the project is chosen here only
              PopupMenuButton<String>(
                icon: const Icon(Icons.more_vert),
                tooltip: 'Actions for ${t.key}',
                onSelected: (a) {
                  // a row may show a name the engine has not heard yet
                  _flushPendingDeletes();
                  if (a == 'project') {
                    if (isProject) {
                      _leaveProject();
                    } else {
                      _setProject(t.key);
                    }
                  } else if (a == 'tag-sync') {
                    _tagSyncPane(t.key);
                  } else if (a == 'synonyms') {
                    _synonyms(t.key);
                  } else if (a == 'rename') {
                    _renameTag(t.key);
                  } else if (a == 'untag') {
                    _deferUntag(t.key);
                  }
                },
                itemBuilder: (_) => [
                  PopupMenuItem(
                      value: 'project',
                      child: Text(isProject ? 'Leave project' : 'Make it the project')),
                  const PopupMenuItem(
                      value: 'tag-sync', child: Text('Sync this tag')),
                  const PopupMenuItem(
                      value: 'synonyms', child: Text('Synonyms')),
                  const PopupMenuItem(
                      value: 'rename', child: Text('Rename tag')),
                  const PopupMenuItem(
                      value: 'untag', child: Text('Remove tag')),
                ],
              ),
            ]),
            onTap: () {
              _q.text = t.key;
              _setView('recall');
            },
          );
        },
      ),
    );
  }

  // The Add form. Keys start empty: a term left in the search box is not a
  // tag the user chose for the new item (issue #2). [value] prefills the note
  // itself (the Android share sheet lands here).
  void _showAdd({String value = ''}) {
    showModalBottomSheet(
      context: context,
      isScrollControlled: true,
      useSafeArea: true,   // a full-height sheet otherwise puts its title under the notch
      showDragHandle: true,
      builder: (ctx) => AddSheet(
        initialValue: value,
        project: _project,
        suggest: _tagMatches,
        onSave: _addSave,
      ),
    );
    // saved, cancelled, or swipe-dismissed: AddSheet's own dispose frees the
    // fields with the route either way.
  }

  // Validate-and-store for the Add sheet: the inline error to show, or null
  // when the record landed (the sheet closes itself; the view change and the
  // snackbar happen here). Kept on the page State so AddSheet stays pumpable
  // in a widget test with no engine.
  Future<String?> _addSave(
      {required String value,
      required String keys,
      required bool encrypt,
      required String passphrase,
      required String repeat}) async {
    // Store the value verbatim (no trim), like the in-place edit path;
    // addSaveError treats whitespace-only as empty.
    final k = _normKeys(keys);
    final err = addSaveError(
        value: value,
        engineReady: _ais != null || widget.survival != null,
        syncing: _syncBlocks(),
        encrypt: encrypt,
        passphrase: passphrase,
        passphraseRepeat: repeat,
        keys: k);
    if (err != null) return err;
    // addSaveError stays quiet when the engine is not ready (the FAB is
    // disabled then), but the share intake opens this sheet without the FAB.
    final h = widget.survival;
    if (_ais == null && h == null) {
      return 'Still loading. Try again in a moment.';
    }
    final messenger = ScaffoldMessenger.of(context);
    // Commit any armed delete BEFORE a background encrypt: a UI-isolate
    // del() must not run on the shared handle while the off-isolate ais_put
    // does (a cross-isolate write race). The sheet is modal, so no new delete
    // can be armed meanwhile.
    _flushPendingDeletes();
    // The one save that adds no live record is a merge: same text, same record
    // (value is identity), restamped to today. Count around the save to say so
    // afterwards; an encrypted save always mints a fresh record (its IV).
    // liveBefore also answers "was the store empty?" for the survival hint.
    final liveBefore = h?.countLive() ?? _ais!.countLive();
    final before = encrypt ? -1 : liveBefore;
    int id = -1;
    try {
      if (h != null) {
        id = h.store(k, value);
      } else if (encrypt) {
        // The seal runs off-isolate on the shared handle: hold the sync flag so
        // a scanned pairing link or a folder pass cannot write beside it.
        _syncBusy = true;
        try {
          id = await _ais!.storeEncryptedAsync(k, value, passphrase);
        } finally {
          _syncBusy = false;
        }
      } else {
        id = _ais!.store(k, value);
      }
    } catch (e) {
      return 'Could not save ($e). Your text is still here: copy it somewhere safe, then restart the app.';
    }
    // The engine returns -1 when nothing was stored (bad args, blob write
    // failure, crypto not built).
    if (!saveSucceeded(id)) return saveOutcomeMessage(id, k);
    if (!mounted) return null;
    // Show the new record at the top of Recent. Saving is not a query: don't
    // drop into a search for it.
    final merged =
        before >= 0 && (h?.countLive() ?? _ais!.countLive()) == before;
    _setView('timeline');
    _runFolderSync(silent: true); // push the new record to peers
    _backupDirty = true;
    _refreshBackupCopy(); // the survival copy tracks every save
    // Inside a project, a save without its tag is the sheet chip's cross: say
    // so, since the project's Recent will not list it.
    final outside = _project.isNotEmpty && !_filedUnderKeys(k, _project);
    messenger.showSnackBar(SnackBar(
        content: Text(outside && !merged
            ? 'Saved outside $_project'
            : saveOutcomeMessage(id, k, merged: merged))));
    _maybeKeepHint(liveBefore, messenger);
    return null;
  }

  @override
  void dispose() {
    _flushPendingDeletes();          // an armed delete must not die with the page
    WidgetsBinding.instance.removeObserver(this);
    _qFocus.dispose();
    _debounce?.cancel();
    _speech.cancel(); // stop any active recognizer session
    // A background LAN sync may still hold this handle by address; close()ing
    // (freeing) it now would be a use-after-free in that isolate. This is the
    // top-level page, so a dispose means the app is going away: let the OS reclaim it.
    if (!_syncBusy) _ais?.close();
    super.dispose();
  }
}

// One row of completion chips under a tag field: THE tag-autocomplete widget,
// shared by the Add sheet, the Edit-tags dialog and the header search field
// (three hand-rolled copies is how rows drift apart here). [lookup] gives the
// existing tags for the token being typed -- the trailing token, split on
// spaces/commas like _normKeys -- and an empty token shows nothing. A tap
// completes that token plus a trailing space and hands focus back to the
// field; [onPick] replaces that default where completion means something else
// (Edit-tags commits a chip), [onCompleted] runs after it (search re-queries:
// a programmatic controller change fires no onChanged).
class TagSuggestRow extends StatefulWidget {
  final TextEditingController controller;
  final FocusNode? focusNode;
  final List<String> Function(String prefix) lookup;
  final void Function(String tag)? onPick;
  final VoidCallback? onCompleted;
  static const int _max = 6;
  const TagSuggestRow(
      {super.key,
      required this.controller,
      required this.lookup,
      this.focusNode,
      this.onPick,
      this.onCompleted});

  // The trailing token, per _normKeys rules (spaces and commas separate tags).
  static String _token(String text) {
    final i = text.lastIndexOf(RegExp(r'[,\s]'));
    return i < 0 ? text : text.substring(i + 1);
  }

  @override
  State<TagSuggestRow> createState() => _TagSuggestRowState();
}

// The lookup runs 100 ms after the last keystroke, so fast typing costs one
// lookup for the final token. Until then the previous chips that still match
// the token stay; an empty token clears them at once.
class _TagSuggestRowState extends State<TagSuggestRow> {
  static const Duration _debounce = Duration(milliseconds: 100);
  Timer? _timer;
  String _tok = ''; // the token _hits were looked up for
  List<String> _hits = const [];

  @override
  void initState() {
    super.initState();
    widget.controller.addListener(_onText);
    _lookupNow();
  }

  @override
  void didUpdateWidget(TagSuggestRow old) {
    super.didUpdateWidget(old);
    if (old.controller != widget.controller) {
      old.controller.removeListener(_onText);
      widget.controller.addListener(_onText);
    }
    if (old.controller != widget.controller || old.lookup != widget.lookup) {
      _timer?.cancel();
      _lookupNow(); // a new field or a new source: the chips follow it
    }
  }

  @override
  void dispose() {
    _timer?.cancel();
    widget.controller.removeListener(_onText);
    super.dispose();
  }

  void _lookupNow() {
    final tok = TagSuggestRow._token(widget.controller.text);
    _tok = tok;
    _hits = tok.isEmpty ? const [] : widget.lookup(tok);
  }

  void _onText() {
    final tok = TagSuggestRow._token(widget.controller.text);
    if (tok == _tok) return; // a cursor move or a change before the token
    _timer?.cancel();
    if (tok.isEmpty) {
      setState(() {
        _tok = '';
        _hits = const [];
      });
      return;
    }
    setState(() {}); // narrow the shown chips to the new token now
    _timer = Timer(_debounce, () {
      if (mounted) setState(_lookupNow);
    });
  }

  void _apply(String tag) {
    final text = widget.controller.text;
    final tok = TagSuggestRow._token(text);
    final head = text.substring(0, text.length - tok.length);
    widget.controller.value = TextEditingValue(
      text: '$head$tag ',
      selection: TextSelection.collapsed(offset: head.length + tag.length + 1),
    );
    widget.onCompleted?.call();
  }

  @override
  Widget build(BuildContext context) {
    final tok = TagSuggestRow._token(widget.controller.text);
    final low = foldKey(tok);
    // A tag already typed in full has nothing left to complete.
    final tags = tok.isEmpty
        ? const <String>[]
        : _hits
            .where((t) =>
                t != tok && (tok == _tok || t.startsWith(low)))
            .take(TagSuggestRow._max)
            .toList();
    if (tags.isEmpty) return const SizedBox.shrink();
    final cs = Theme.of(context).colorScheme;
    return Padding(
      padding: const EdgeInsets.only(top: 6),
      // One row, never a wrap: scrolls sideways instead of growing down
      // and pushing the field it belongs to off the keyboard.
      child: SingleChildScrollView(
        scrollDirection: Axis.horizontal,
        child: Row(children: [
          for (final t in tags)
            Padding(
              padding: const EdgeInsets.only(right: 6),
              // Filled and borderless, so a completion never reads as
              // the outlined filter chips under the search bar.
              child: ActionChip(
                label: Text(t),
                visualDensity: VisualDensity.compact,
                backgroundColor: cs.secondaryContainer,
                labelStyle: TextStyle(color: cs.onSecondaryContainer),
                side: BorderSide.none,
                shape: const StadiumBorder(),
                onPressed: () {
                  if (widget.onPick != null) {
                    widget.onPick!(t);
                  } else {
                    _apply(t);
                  }
                  widget.focusNode?.requestFocus();
                },
              ),
            ),
        ]),
      ),
    );
  }
}

// The open forms, each telling whether it holds typed text not saved yet, once a
// save in progress has ended.
final _drafts = <Future<bool> Function()>[];

// The Add form, extracted from _showAdd so a widget test can pump it with a
// fake [onSave] and [suggest] (the real ones need the engine, which
// `flutter test` never has). Owns its fields: State.dispose frees them at
// route teardown, the timing _OwnedFields exists to guarantee.
class AddSheet extends StatefulWidget {
  final String initialValue;
  final String initialKeys;
  // The active project: its chip leads the tag field and is one of the tags
  // unless its cross is tapped, which leaves this one item out ('' = none).
  final String project;
  // Existing tags for the token being typed (busiest first, already capped).
  final List<String> Function(String prefix) suggest;
  // Validate-and-store. Returns the inline error to show, or null when the
  // record landed and the sheet may close. Gets the raw field texts, the
  // confirmation [repeat] included: the match check is validation, and
  // validation lives behind this seam (add_validation.dart).
  final Future<String?> Function(
      {required String value,
      required String keys,
      required bool encrypt,
      required String passphrase,
      required String repeat}) onSave;
  const AddSheet(
      {super.key,
      this.initialValue = '',
      this.initialKeys = '',
      this.project = '',
      required this.suggest,
      required this.onSave});
  @override
  State<AddSheet> createState() => _AddSheetState();
}

class _AddSheetState extends State<AddSheet> {
  late final _valCtrl = TextEditingController(text: widget.initialValue);
  late final _keysCtrl = TextEditingController(text: widget.initialKeys);
  final _ppCtrl = TextEditingController();
  final _pp2Ctrl = TextEditingController();
  final _keysFocus = FocusNode();
  final _ppFocus = FocusNode();
  final _pp2Focus = FocusNode();
  final _fieldsKey = GlobalKey(); // the same fields when the layout changes
  bool _encrypt = false; // off by default
  bool _saving = false;  // true from the tap until the sheet closes or the error shows
  bool _ppShow = false;  // the sealing passphrase revealed, both fields at once
  bool _projOut = false; // the project chip's cross: this item goes without it
  String? _error;        // in-sheet feedback so a save never fails silently

  // The project's chip is one of the tags unless its cross was tapped; typed
  // by hand it counts once.
  String get _keysOut {
    final p = widget.project, t = _keysCtrl.text;
    if (p.isEmpty || _projOut) return t;
    final has =
        foldKey(t).replaceAll(',', ' ').split(RegExp(r'\s+')).contains(p);
    return has ? t : '$p $t';
  }

  // A sheet with typed text closes only by Cancel or Save: a tap on the dimmed
  // page or the back gesture must not throw a draft away (web issue #3).
  bool get _untouched =>
      _valCtrl.text == widget.initialValue &&
      _keysCtrl.text == widget.initialKeys &&
      _ppCtrl.text.isEmpty &&
      _pp2Ctrl.text.isEmpty;

  @override
  void initState() {
    super.initState();
    for (final c in [_valCtrl, _keysCtrl, _ppCtrl, _pp2Ctrl]) {
      c.addListener(_touched);
    }
    _drafts.add(_unsaved);
  }

  Future<bool> _unsaved() async {
    while (_saving) {
      await Future<void>.delayed(const Duration(milliseconds: 50));
    }
    // a sheet that saved is on its way out, its text still in it
    return mounted && !_untouched && (ModalRoute.of(context)?.isActive ?? true);
  }

  void _touched() => setState(() {});

  @override
  void dispose() {
    _valCtrl.dispose();
    _keysCtrl.dispose();
    _ppCtrl.dispose();
    _pp2Ctrl.dispose();
    _keysFocus.dispose();
    _ppFocus.dispose();
    _pp2Focus.dispose();
    _drafts.remove(_unsaved);
    if (_encrypt) _setPrivate(false);
    super.dispose();
  }

  Future<void> _save() async {
    // Two taps in one frame, before the button disables, ran this twice: two
    // records and two pops, the second taking the page under the sheet.
    if (_saving) return;
    setState(() {
      _saving = true;
      _error = null;
    });
    final err = await widget.onSave(
        value: _valCtrl.text,
        keys: _keysOut,
        encrypt: _encrypt,
        passphrase: _ppCtrl.text,
        repeat: _pp2Ctrl.text);
    // The sheet is swipe-dismissible during "Locking…", and setState on a
    // disposed element throws.
    if (!mounted) return;
    if (err != null) {
      setState(() {
        _saving = false;
        _error = err;
      });
      return;
    }
    Navigator.of(context).pop();
  }

  void _eye() => setState(() => _ppShow = !_ppShow);

  // The calendar icon in the Tags field: the chosen day lands in the text as
  // due:YYYY-MM-DD, replacing a due:DATE tag already there, caret after it.
  Future<void> _pickDue() async {
    final day = await pickDueDay(context);
    if (day == null || !mounted) return;
    final tag = 'due:${dueDay(day)}';
    final text = withDueTag(_keysCtrl.text, dueDay(day));
    _keysCtrl.value = TextEditingValue(
        text: text,
        selection:
            TextSelection.collapsed(offset: text.indexOf(tag) + tag.length));
    _keysFocus.requestFocus();
  }

  // The fields, in the order they are read; build() places them.
  List<Widget> _fields(BuildContext context) => [
        // The thing being saved comes first, then how to find it again. The
        // other order asked for the label before the thing it labels, which
        // is not how anyone describes what they are doing.
        TextField(
          controller: _valCtrl,
          autofocus: true,
          minLines: 2,
          maxLines: 5,
          decoration: const InputDecoration(
            labelText: 'What to remember',
            hintText: 'a link, a note, a phone number…',
            border: OutlineInputBorder(),
          ),
        ),
        const SizedBox(height: 12),
        TextField(
          controller: _keysCtrl,
          focusNode: _keysFocus,
          autocorrect: false, // tags: iOS would rewrite one silently
          enableSuggestions: false,
          decoration: InputDecoration(
            labelText: 'Tags',
            hintText: 'e.g. venice italy hotel',
            helperText: 'Separate with spaces',
            border: const OutlineInputBorder(),
            suffixIcon: IconButton(
              icon: const Icon(Icons.event),
              tooltip: 'Remind me on a day',
              onPressed: _pickDue,
            ),
            prefixIcon: widget.project.isEmpty || _projOut
                ? null
                : Padding(
                    padding: const EdgeInsets.only(left: 8, right: 4),
                    child: InputChip(
                      avatar: const Icon(Icons.label, size: 18),
                      label: Text(widget.project, overflow: TextOverflow.ellipsis),
                      onDeleted: () => setState(() => _projOut = true),
                      deleteButtonTooltipMessage:
                          'Leave this item out of ${widget.project}',
                      visualDensity: VisualDensity.compact,
                    ),
                  ),
          ),
        ),
        TagSuggestRow(
          controller: _keysCtrl,
          focusNode: _keysFocus,
          lookup: widget.suggest,
        ),
        const SizedBox(height: 4),
        SwitchListTile(
          contentPadding: EdgeInsets.zero,
          title: const Text('Lock with a password'),
          value: _encrypt,
          // On moves to the password, as the web pages do: the fields it adds
          // are under the keyboard until something scrolls to them. Off takes
          // the stale state with it: a mismatch error that no longer applies,
          // and a revealed password that would come back revealed.
          onChanged: (b) {
            setState(() {
              if (b != _encrypt) _setPrivate(b);
              _encrypt = b;
              if (!b) {
                _error = null;
                _ppShow = false;
              }
            });
            if (b) _ppFocus.requestFocus();
          },
        ),
        if (_encrypt) ...[
          // one state for both: either eye reveals both
          _PasswordField(_ppCtrl, 'Password',
              focus: _ppFocus,
              next: _pp2Focus,
              // the repeat field and the warning come into view with it (10
              // lines of 13: Android scales a large number less)
              below: MediaQuery.textScalerOf(context).scale(13) * 10,
              shown: _ppShow, what: 'passwords', onEye: _eye),
          const SizedBox(height: 8),
          _PasswordField(_pp2Ctrl, 'Repeat password',
              focus: _pp2Focus,
              shown: _ppShow, what: 'passwords', onEye: _eye),
          Padding(
            padding: const EdgeInsets.only(top: 6, bottom: 4),
            child: Text('Forget this password and the note is gone for good.',
                style: Theme.of(context).textTheme.bodySmall?.copyWith(
                    color: Theme.of(context).colorScheme.onSurfaceVariant)),
          ),
        ],
      ];

  // Needs a bounded height (a modal bottom sheet gives one): the pinned layout
  // puts the fields in a Flexible.
  @override
  Widget build(BuildContext context) {
    final mq = MediaQuery.of(context);
    final title = Text('New item',
        style: Theme.of(context).textTheme.titleMedium);
    final error = _error == null
        ? null
        : Padding(
            padding: const EdgeInsets.only(top: 2, bottom: 6),
            child: Text(_error!,
                style: TextStyle(color: Theme.of(context).colorScheme.error)),
          );
    final save = FilledButton.icon(
      icon: _saving
          ? const SizedBox(
              width: 16, height: 16,
              child: CircularProgressIndicator(strokeWidth: 2))
          : const Icon(Icons.check),
      label: Text(_saving ? (_encrypt ? 'Locking…' : 'Saving…') : 'Save'),
      onPressed: _saving ? null : _save,
    );
    final cancel = TextButton(
      onPressed: () => Navigator.of(context).pop(),
      child: const Text('Cancel'),
    );
    return PopScope(
      canPop: _untouched,
      child: Padding(
      // Above the keyboard, or above the home indicator when it is down.
      padding: EdgeInsets.only(
          bottom: max(mq.viewInsets.bottom, mq.viewPadding.bottom) + 16,
          left: 16, right: 16, top: 4),
      child: LayoutBuilder(builder: (context, box) {
        // Save is pinned under a scrolling field area, so it stays above the
        // keyboard however tall the note and the password fields get. With Save
        // inside the scroll view a three-line note on a phone pushed it under
        // the keyboard, out of sight until the user guessed to scroll. When
        // the keyboard leaves too little for that split (a phone in landscape
        // left a 10 px slit for the fields), the whole form scrolls, Save last.
        // 240 leaves the fields about 100 px, one note field, before the
        // split is given up: a landscape phone with the keyboard folded away
        // kept Save below the fold at 280. The password fields need the room.
        final pinned = box.maxHeight >= (_encrypt ? 300 : 240);
        final fields = Column(
          key: _fieldsKey,
          mainAxisSize: MainAxisSize.min,
          crossAxisAlignment: CrossAxisAlignment.stretch,
          children: _fields(context),
        );
        if (!pinned) {
          return SingleChildScrollView(
            child: Column(
              mainAxisSize: MainAxisSize.min,
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: [
                title,
                const SizedBox(height: 14),
                fields,
                if (error != null) error,
                const SizedBox(height: 16),
                save,
                cancel,
              ],
            ),
          );
        }
        return Column(
          mainAxisSize: MainAxisSize.min,
          crossAxisAlignment: CrossAxisAlignment.stretch,
          children: [
            title,
            const SizedBox(height: 14),
            Flexible(
              child: SingleChildScrollView(child: fields),
            ),
            if (error != null) error,
            const SizedBox(height: 16),
            save,
            cancel,
          ],
        );
      }),
    ),
    );
  }
}

// The Edit-tags dialog, extracted from _editKeys so a widget test can pump it
// with a fake [suggest]. Pops with the edited tag list on Apply (any token
// still in the field is committed first), or null on Cancel. Owns and frees
// its own field and focus node.
class EditTagsDialog extends StatefulWidget {
  final List<String> initial;
  final List<String> Function(String prefix) suggest;
  const EditTagsDialog({super.key, required this.initial, required this.suggest});
  @override
  State<EditTagsDialog> createState() => _EditTagsDialogState();
}

class _EditTagsDialogState extends State<EditTagsDialog> {
  late final List<String> _tags = [...widget.initial];
  final _ctrl = TextEditingController();
  final _focus = FocusNode();

  @override
  void initState() {
    super.initState();
    _drafts.add(_unsaved);
  }

  Future<bool> _unsaved() async => !_untouched;

  @override
  void dispose() {
    _ctrl.dispose();
    _focus.dispose();
    _drafts.remove(_unsaved);
    super.dispose();
  }

  // Split on spaces/commas so a pasted or submitted multi-word string becomes
  // one chip PER tag, matching how the engine tokenizes on update.
  void _addToken(String raw) {
    final parts =
        raw.split(RegExp(r'[,\s]+')).where((p) => p.isNotEmpty).toList();
    final fresh = parts.where((p) => !_tags.contains(p)).toList();
    if (fresh.isEmpty) return;
    setState(() => _tags.addAll(fresh));
  }

  // The calendar icon: the chosen day is committed as a chip, as a typed
  // token is, in place of a due:DATE chip already there.
  Future<void> _pickDue() async {
    final day = await pickDueDay(context);
    if (day == null || !mounted) return;
    final tags = withDueChip(_tags, dueDay(day));
    setState(() => _tags
      ..clear()
      ..addAll(tags));
    _focus.requestFocus();
  }

  // Same rule as the Add sheet: an edited tag list closes only by Cancel or Apply.
  bool get _untouched =>
      _ctrl.text.isEmpty && _tags.join(' ') == widget.initial.join(' ');

  @override
  Widget build(BuildContext context) => PopScope(
      canPop: _untouched,
      child: AlertDialog(
        title: const Text('Edit tags'),
        content: Column(
          mainAxisSize: MainAxisSize.min,
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            if (_tags.isNotEmpty)
              Wrap(
                spacing: 6,
                runSpacing: 4,
                children: [
                  for (final t in _tags)
                    InputChip(
                      label: Text(t),
                      visualDensity: VisualDensity.compact,
                      onDeleted: () => setState(() => _tags.remove(t)),
                    ),
                ],
              ),
            const SizedBox(height: 8),
            TextField(
              controller: _ctrl,
              focusNode: _focus,
              autofocus: true,
              autocorrect: false, // tags: iOS would rewrite one silently
              enableSuggestions: false,
              decoration: InputDecoration(
                hintText: 'Add a tag',
                suffixIcon: IconButton(
                  icon: const Icon(Icons.event),
                  tooltip: 'Remind me on a day',
                  onPressed: _pickDue,
                ),
              ),
              onChanged: (v) {
                // a space or comma commits the token in progress
                if (v.endsWith(' ') || v.endsWith(',')) {
                  _addToken(v.substring(0, v.length - 1));
                  _ctrl.clear();
                }
              },
              onSubmitted: (v) {
                _addToken(v);
                _ctrl.clear();
                _focus.requestFocus();
              },
            ),
            // A suggestion tap commits straight to a chip: the field's own
            // "space commits" rule above never sees a programmatic completion.
            // Tags already chipped are not re-offered.
            TagSuggestRow(
              controller: _ctrl,
              focusNode: _focus,
              lookup: (p) =>
                  widget.suggest(p).where((t) => !_tags.contains(t)).toList(),
              onPick: (t) {
                _addToken(t);
                _ctrl.clear();
              },
            ),
          ],
        ),
        actions: [
          TextButton(
              onPressed: () => Navigator.pop(context, null),
              child: const Text('Cancel')),
          FilledButton(
              onPressed: () {
                _addToken(_ctrl.text); // capture any token still in the field
                Navigator.pop(context, List<String>.of(_tags));
              },
              child: const Text('Apply')),
        ],
      ));
}

// Owns a dialog's or sheet's TextEditingControllers/FocusNodes and frees them in
// its own dispose(). Mounted INSIDE the route, so the framework runs that dispose
// at route teardown, after the exit animation, and unmounts deepest-first -- the
// fields have already detached. Freeing at pop instead (a .whenComplete, or the
// line after `await showDialog`) runs while the closing route's fields still
// listen, and every Save and Cancel dies on the '_dependents.isEmpty' red screen.
// Reading `ctrl.text` right after the await stays safe: the pop resolves it
// before the animation, the teardown that frees the field comes after.
// [unsaved] is the form's entry in _drafts.
class _OwnedFields extends StatefulWidget {
  final List<ChangeNotifier> owned;
  final Future<bool> Function()? unsaved;
  final Widget child;
  const _OwnedFields({required this.owned, this.unsaved, required this.child});
  @override
  State<_OwnedFields> createState() => _OwnedFieldsState();
}

class _OwnedFieldsState extends State<_OwnedFields> {
  @override
  void initState() {
    super.initState();
    if (widget.unsaved != null) _drafts.add(_unsaved);
  }

  // not on a page closing already, its text still in it
  Future<bool> _unsaved() async =>
      await widget.unsaved!() && mounted && (ModalRoute.of(context)?.isActive ?? true);

  @override
  void dispose() {
    _drafts.remove(_unsaved);
    for (final n in widget.owned) {
      n.dispose();
    }
    super.dispose();
  }

  @override
  Widget build(BuildContext context) => widget.child;
}

/// The clock [_AutoLock] reads, for the tests to move.
@visibleForTesting
DateTime Function() autoLockClock = DateTime.now;

// Keeps the screen out of the app switcher. Android: a window flag. iOS: a cover
// over the switcher's picture, which can be taken before the one _AutoLock draws
// (SceneDelegate.swift). Counted: the Unlock dialog goes after the note it opened
// has come, and must not end the note's own.
int _privateCount = 0;
Future<void> _setPrivate(bool on) async {
  _privateCount += on ? 1 : -1;
  if (_privateCount != (on ? 1 : 0)) return;
  try {
    await const MethodChannel('ais/screen').invokeMethod<bool>('private', on);
  } catch (_) {}
}

// Around the Unlock dialog, and the Details page while a locked note is open
// ([active]): calls [onLock] when a time limit in GUI.md passes, and keeps what
// it holds out of the app switcher.
class _AutoLock extends StatefulWidget {
  final bool active;
  final Listenable typing;
  final VoidCallback onLock;
  final Widget child;
  const _AutoLock(
      {required this.active,
      required this.typing,
      required this.onLock,
      required this.child});
  @override
  State<_AutoLock> createState() => _AutoLockState();
}

// A password, hidden until its eye is tapped. Shown, a field is an ordinary one
// to the keyboard, which must not correct, learn or restyle what is typed.
class _PasswordField extends StatelessWidget {
  final TextEditingController ctrl;
  final String label, what;
  final bool shown, autofocus;
  final VoidCallback onEye;
  final FocusNode? focus;
  final FocusNode? next; // the field the keyboard's Next goes to, past the eye
  final String? error;
  final ValueChanged<String>? onSubmitted;
  final double below; // how much under it a scroll to the field shows too
  const _PasswordField(this.ctrl, this.label,
      {required this.shown,
      required this.onEye,
      this.what = 'password',
      this.autofocus = false,
      this.focus,
      this.next,
      this.error,
      this.below = 20,
      this.onSubmitted});

  @override
  Widget build(BuildContext context) => TextField(
        controller: ctrl,
        scrollPadding: EdgeInsets.fromLTRB(20, 20, 20, below),
        focusNode: focus,
        autofocus: autofocus,
        obscureText: !shown,
        autocorrect: false,
        enableSuggestions: false,
        enableIMEPersonalizedLearning: false,
        smartDashesType: SmartDashesType.disabled,
        smartQuotesType: SmartQuotesType.disabled,
        textInputAction: next == null ? null : TextInputAction.next,
        onSubmitted: next == null ? onSubmitted : (_) => next!.requestFocus(),
        decoration: InputDecoration(
          labelText: label,
          errorText: error,
          border: const OutlineInputBorder(),
          suffixIcon: IconButton(
            icon: Icon(shown ? Icons.visibility_off : Icons.visibility),
            tooltip: '${shown ? 'Hide' : 'Show'} $what',
            onPressed: onEye,
          ),
        ),
      );
}

// Asks for a locked note's password and pops with the text it opens and the
// password. A wrong one stays in the field, selected. [_AutoLock]'s limits close it.
class _UnlockDialog extends StatefulWidget {
  final Future<String?> Function(String pass) reveal;
  const _UnlockDialog({required this.reveal});
  @override
  State<_UnlockDialog> createState() => _UnlockDialogState();
}

class _UnlockDialogState extends State<_UnlockDialog> {
  final _ctrl = TextEditingController();
  final _focus = FocusNode();
  bool _shown = false, _busy = false;
  String? _error;

  @override
  void dispose() {
    _ctrl.dispose();
    _focus.dispose();
    super.dispose();
  }

  // Not a dialog already closing: this pop would take the page under it.
  void _close([(String, String)? opened]) {
    if (ModalRoute.of(context)?.isCurrent ?? false) Navigator.pop(context, opened);
  }

  void _refuse(String why) {
    setState(() => _error = why);
    _ctrl.selection =
        TextSelection(baseOffset: 0, extentOffset: _ctrl.text.length);
    _focus.requestFocus();
  }

  Future<void> _go() async {
    if (_busy) return;
    final pass = _ctrl.text;
    if (pass.isEmpty) return _refuse('Type the password first.');
    setState(() {
      _busy = true;
      _error = null;
    });
    final clear = await widget.reveal(pass);
    if (!mounted) return;
    setState(() => _busy = false);
    // The user left while it opened: it stays locked, since the page that shows
    // it counts the time away from the moment the app goes out of sight.
    final seen = WidgetsBinding.instance.lifecycleState;
    if (seen == AppLifecycleState.hidden || seen == AppLifecycleState.paused) return;
    clear == null ? _refuse('Wrong password. Try again.') : _close((clear, pass));
  }

  @override
  Widget build(BuildContext context) => _AutoLock(
        active: true,
        typing: _ctrl,
        onLock: _close,
        child: AlertDialog(
          title: const Text('Unlock'),
          content: _PasswordField(_ctrl, 'Password',
              focus: _focus,
              autofocus: true,
              shown: _shown,
              error: _error,
              onEye: () => setState(() => _shown = !_shown),
              onSubmitted: (_) => _go()),
          actions: [
            TextButton(onPressed: _close, child: const Text('Cancel')),
            FilledButton(
                onPressed: _busy ? null : _go,
                child: Text(_busy ? 'Unlocking…' : 'Unlock')),
          ],
        ),
      );
}

class _AutoLockState extends State<_AutoLock> with WidgetsBindingObserver {
  static const _away = Duration(minutes: 2), _idle = Duration(minutes: 5);
  Timer? _timer;
  DateTime _touched = autoLockClock();
  DateTime? _left; // when the app went out of sight
  bool _covered = false;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    widget.typing.addListener(_touch);
    HardwareKeyboard.instance.addHandler(_key);
    if (widget.active) _start();
  }

  @override
  void didUpdateWidget(_AutoLock old) {
    super.didUpdateWidget(old);
    if (widget.active != old.active) widget.active ? _start() : _stop();
  }

  @override
  void dispose() {
    WidgetsBinding.instance.removeObserver(this);
    widget.typing.removeListener(_touch);
    HardwareKeyboard.instance.removeHandler(_key);
    if (widget.active) _stop();
    super.dispose();
  }

  void _start() {
    _touched = autoLockClock();
    _timer = Timer.periodic(const Duration(seconds: 5), (_) => _check());
    _setPrivate(true);
  }

  void _stop() {
    _timer?.cancel();
    _setPrivate(false);
  }

  void _touch() => _touched = autoLockClock();

  bool _key(KeyEvent _) {
    _touch();
    return false; // seen, not taken
  }

  void _check() {
    final now = autoLockClock(), left = _left;
    if (widget.active &&
        (left != null
            ? now.difference(left) >= _away
            : now.difference(_touched) >= _idle)) {
      widget.onLock();
    }
  }

  @override
  void didChangeAppLifecycleState(AppLifecycleState state) {
    _check(); // timers stall in the background, and a frame can come before resumed
    if (state == AppLifecycleState.resumed) {
      _left = null;
      _touch();
    } else if (state != AppLifecycleState.inactive) {
      _left ??= autoLockClock();
    }
    setState(() => _covered = defaultTargetPlatform == TargetPlatform.iOS &&
        state != AppLifecycleState.resumed);
  }

  @override
  Widget build(BuildContext context) => Listener(
        behavior: HitTestBehavior.translucent,
        onPointerDown: (_) => _touch(),
        onPointerMove: (_) => _touch(),
        onPointerHover: (_) => _touch(),
        onPointerSignal: (_) => _touch(),
        child: Stack(fit: StackFit.expand, children: [
          widget.child,
          if (_covered && widget.active)
            ColoredBox(color: Theme.of(context).colorScheme.surface),
        ]),
      );
}

// A link as a code for the other device's camera.
Widget _qrBox(String data) => Container(
      color: Colors.white,
      padding: const EdgeInsets.all(8),
      child: QrImageView(
        data: data,
        version: QrVersions.auto,
        size: 180,
        backgroundColor: Colors.white,
        errorStateBuilder: (ctx, err) => const SizedBox(
          width: 180,
          height: 180,
          child: Center(child: Text('QR unavailable')),
        ),
      ),
    );

/// Get AIS on the other device: the download page as a code. Apart from Show a
/// code, whose link only an installed AIS opens and whose wait ends after five
/// minutes, less than an install can take.
class GetAisDialog extends StatelessWidget {
  const GetAisDialog({super.key});

  @override
  Widget build(BuildContext context) => AlertDialog(
        title: const Text('Get AIS on the other device'),
        // The width is bounded for the reason given in _SyncWaitDialog.
        content: SizedBox(
          width: 260,
          child: SingleChildScrollView(
            child: Column(mainAxisSize: MainAxisSize.min, children: [
              const Text('Point its camera at this code and install AIS from '
                  'the page that opens. Then come back and choose Show a code.'),
              const SizedBox(height: 12),
              _qrBox(kDownloadUrl),
              const SizedBox(height: 12),
              SelectableText(kDownloadUrl,
                  style: Theme.of(context).textTheme.bodySmall),
            ]),
          ),
        ),
        actions: [
          TextButton(
              onPressed: () => Navigator.pop(context),
              child: const Text('Close')),
        ],
      );
}

// A barrier dialog shown while a sync FFI call blocks: it keeps the UI off the
// shared engine handle during the sync and closes itself when the future
// completes (peer done, or timeout). The barrier does not dismiss it; its Hide
// button does. Used by both receive and send.
class _SyncWaitDialog extends StatefulWidget {
  final String title;
  final String? qrData;       // ais:// pairing link; shown as a QR on host, null hides it
  final String? commandLabel; // line shown above the command (host); null hides it
  final String? command;      // shown on host; null on join
  final String? intro;        // what to do next, and on WHICH device
  final String? lead;         // one line right above the QR (a tag sync's scope)
  final String waiting;
  final String? note;         // honest caption: hiding does NOT stop the sync
  final Future<int> done;
  const _SyncWaitDialog(
      {required this.title,
      this.qrData,
      this.commandLabel,
      this.command,
      this.intro,
      this.lead,
      required this.waiting,
      this.note,
      required this.done});
  @override
  State<_SyncWaitDialog> createState() => _SyncWaitDialogState();
}

class _SyncWaitDialogState extends State<_SyncWaitDialog> {
  @override
  void initState() {
    super.initState();
    // Auto-close on finish: pop(false) means "completed on its own", pop(true) is
    // the user hiding it.
    widget.done.whenComplete(() {
      if (mounted) Navigator.of(context).pop(false);
    });
  }

  @override
  Widget build(BuildContext context) => AlertDialog(
        title: Text(widget.title),
        // Bound the width: QrImageView is a CustomPaint with no intrinsic size,
        // so an unbounded-width AlertDialog content collapses it and the whole
        // card never paints. The scroll view (a small screen, large text) sits
        // inside that width: AlertDialog's own scrollable asks the QR for an
        // intrinsic size, which its LayoutBuilder refuses, and nothing paints.
        content: SizedBox(
          width: 260,
          child: SingleChildScrollView(
          child: Column(
          mainAxisSize: MainAxisSize.min,
          children: [
            if (widget.intro != null) ...[
              Text(widget.intro!, style: Theme.of(context).textTheme.bodySmall),
              const SizedBox(height: 12),
            ],
            if (widget.lead != null) ...[
              Text(widget.lead!),
              const SizedBox(height: 8),
            ],
            if (widget.qrData != null) ...[
              _qrBox(widget.qrData!),
              const SizedBox(height: 16),
            ],
            if (widget.command != null) ...[
              Text(widget.commandLabel ?? ''),
              const SizedBox(height: 8),
              SelectableText(widget.command!,
                  style: Theme.of(context)
                      .textTheme
                      .bodySmall
                      ?.copyWith(fontFamily: 'monospace')),
              // Selecting monospace text is fiddly on a phone, and the fallback
              // when a camera refuses the ais:// scheme is retyping 32 hex chars.
              Align(
                alignment: Alignment.centerLeft,
                child: TextButton.icon(
                  icon: const Icon(Icons.copy, size: 16),
                  label: const Text('Copy'),
                  onPressed: () {
                    Clipboard.setData(ClipboardData(text: widget.command!));
                    ScaffoldMessenger.of(context).showSnackBar(const SnackBar(
                        content: Text('Address and code copied')));
                  },
                ),
              ),
              const SizedBox(height: 8),
            ],
            Row(mainAxisSize: MainAxisSize.min, children: [
              const SizedBox(
                  width: 16,
                  height: 16,
                  child: CircularProgressIndicator(strokeWidth: 2)),
              const SizedBox(width: 12),
              Flexible(child: Text(widget.waiting)),
            ]),
            if (widget.note != null) ...[
              const SizedBox(height: 12),
              Text(widget.note!,
                  style: Theme.of(context)
                      .textTheme
                      .bodySmall
                      ?.copyWith(color: Theme.of(context).colorScheme.onSurfaceVariant)),
            ],
          ],
        ))),
        actions: [
          // "Hide", not "Cancel": an in-flight network sync cannot be safely
          // aborted mid-merge, so this only dismisses the dialog; the sync keeps
          // running and the result arrives as a snackbar, except a Host that
          // fails or times out after Hide, which stays silent.
          TextButton(
              onPressed: () => Navigator.pop(context, true),
              child: const Text('Hide')),
        ],
      );
}

/// The waiting dialog of a host, for a widget test: the class is private and
/// only a sync that holds the engine opens it.
@visibleForTesting
Widget syncWaitDialogForTest({required String qrData, required String command}) =>
    _SyncWaitDialog(
        title: 'Show a code',
        qrData: qrData,
        commandLabel: 'Or type the address and code on the other device:',
        command: command,
        intro: 'On your OTHER device: point its camera at this code.',
        lead: 'Only the items tagged trip. Nothing is deleted.',
        waiting: 'Waiting for the other device...',
        note: 'Keep AIS open until the other device has joined.',
        done: Completer<int>().future);

// One action on a whole set inside its Undo window: Remove tag, Rename tag,
// Delete all these items.
class _GroupOp {
  final String said; // the snackbar's words
  final int seconds; // the Undo window
  final int Function() now; // the engine call, in place
  final Future<int> Function() later; // the same call off the UI isolate
  final void Function(int n) done; // the lists once the engine answered N
  final String? Function(int n) problem; // what to say when it fell short
  final VoidCallback? undone;
  final Set<int> ids; // item rows hidden meanwhile
  final String? hideTag; // the Tags row hidden meanwhile,
  final String? showAs; // or shown under this name
  const _GroupOp(
      {required this.said,
      required this.seconds,
      required this.now,
      required this.later,
      required this.done,
      required this.problem,
      this.undone,
      this.ids = const {},
      this.hideTag,
      this.showAs});
}

// "Rename TAG": one field; Rename is off until the text is one tag other than
// TAG. Pops the new name.
class _RenameTagDialog extends StatefulWidget {
  final String old;
  final Synonyms synonyms;
  final TagRow? Function(String typed) existing;
  const _RenameTagDialog(
      {required this.old, required this.synonyms, required this.existing});
  @override
  State<_RenameTagDialog> createState() => _RenameTagDialogState();
}

class _RenameTagDialogState extends State<_RenameTagDialog> {
  late final _ctrl = TextEditingController(text: widget.old)
    ..selection = TextSelection(baseOffset: 0, extentOffset: widget.old.length);

  @override
  void dispose() {
    _ctrl.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final typed = _ctrl.text.trim();
    final check = renameCheck(widget.old, typed);
    final joins = check == RenameCheck.ok ? widget.existing(typed) : null;
    void go() {
      if (check == RenameCheck.ok) Navigator.pop(context, typed);
    }

    return AlertDialog(
      scrollable: true,
      title: Text('Rename ${widget.old}'),
      content: TextField(
        controller: _ctrl,
        autofocus: true,
        autocorrect: false,
        enableSuggestions: false,
        textCapitalization: TextCapitalization.none,
        onChanged: (_) => setState(() {}),
        onSubmitted: (_) => go(),
        decoration: InputDecoration(
          labelText: 'New name',
          errorText: check == RenameCheck.notOneTag ? renameNotOneTag : null,
          errorMaxLines: 3,
          helperText: check != RenameCheck.ok
              ? null
              : renameJoins(widget.old, joins?.key ?? _ctrl.text.trim(),
                  joins?.count, widget.synonyms),
          helperMaxLines: 4,
        ),
      ),
      actions: [
        TextButton(
            onPressed: () => Navigator.pop(context),
            child: const Text('Cancel')),
        FilledButton(
            onPressed: check == RenameCheck.ok ? go : null,
            child: const Text('Rename')),
      ],
    );
  }
}

// "Synonyms of TAG": the group with a cross on each, and a field that adds one.
// It stays open, so several can be added in a row.
class _SynonymsDialog extends StatefulWidget {
  final String tag;
  final Synonyms Function() synonyms; // as the engine has them now
  final int? Function(String typed) count; // the items under a tag, null = no tag
  final List<String> Function(String prefix) suggest;
  final int Function(String tag, String? other) change; // the engine's code
  const _SynonymsDialog(
      {required this.tag,
      required this.synonyms,
      required this.count,
      required this.suggest,
      required this.change});
  @override
  State<_SynonymsDialog> createState() => _SynonymsDialogState();
}

class _SynonymsDialogState extends State<_SynonymsDialog> {
  final _ctrl = TextEditingController();
  final _focus = FocusNode();
  final _entry = GlobalKey(); // the field, its message and the suggestions
  Timer? _removed;
  String? _problem;

  @override
  void dispose() {
    _removed?.cancel();
    _ctrl.dispose();
    _focus.dispose();
    super.dispose();
  }

  void _change(String tag, String? other) {
    final rc = widget.change(tag, other);
    setState(() => _problem = synonymProblem(rc));
    if (rc >= 0 && other != null) _ctrl.clear();
  }

  // A double tap takes one: the next chip has slid under the finger.
  void _remove(String tag) {
    if (_removed?.isActive ?? false) return;
    _removed = Timer(const Duration(milliseconds: 400), () {});
    _change(tag, null);
  }

  // The tag itself and what it has already are nothing to add.
  List<String> _suggest(String prefix) {
    final has = {foldKey(widget.tag), ...synonymsOf(widget.synonyms(), widget.tag)};
    return widget.suggest(prefix).where((t) => !has.contains(t)).toList();
  }

  // A message or a suggestion that appears above the keyboard is scrolled to.
  bool _grew(SizeChangedLayoutNotification _) {
    WidgetsBinding.instance.addPostFrameCallback((_) {
      final at = _entry.currentContext;
      if (at != null && at.mounted && _focus.hasFocus) {
        Scrollable.ensureVisible(at,
            alignmentPolicy: ScrollPositionAlignmentPolicy.keepVisibleAtEnd);
      }
    });
    return true;
  }

  @override
  Widget build(BuildContext context) {
    final syn = widget.synonyms(), others = synonymsOf(syn, widget.tag);
    final typed = _ctrl.text.trim();
    final due = isDueDateTag(foldKey(typed));
    final check = due || others.contains(foldKey(typed))
        ? RenameCheck.same
        : renameCheck(widget.tag, typed);
    void add() {
      if (check == RenameCheck.ok) _change(widget.tag, typed);
      _focus.requestFocus();
    }

    return AlertDialog(
      scrollable: true,
      title: Text('Synonyms of ${widget.tag}'),
      content: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          const Text('A search for one finds the items of all. Each item keeps '
              'its own tags.'),
          const SizedBox(height: 8),
          Wrap(spacing: 8, runSpacing: 4, children: [
            for (final o in others)
              InputChip(
                label: Text(o),
                visualDensity: VisualDensity.compact,
                onDeleted: () => _remove(o),
                deleteButtonTooltipMessage: 'Remove $o',
              ),
          ]),
          NotificationListener<SizeChangedLayoutNotification>(
            onNotification: _grew,
            child: SizeChangedLayoutNotifier(
              key: _entry,
              child: Column(mainAxisSize: MainAxisSize.min, children: [
                TextField(
                  controller: _ctrl,
                  focusNode: _focus,
                  autofocus: others.isEmpty,
                  autocorrect: false,
                  enableSuggestions: false,
                  textCapitalization: TextCapitalization.none,
                  onChanged: (_) => setState(() => _problem = null),
                  onSubmitted: (_) => add(),
                  decoration: InputDecoration(
                    labelText: 'Another tag for the same thing',
                    errorText: _problem ??
                        (check == RenameCheck.notOneTag ? renameNotOneTag : null),
                    errorMaxLines: 3,
                    helperText: due
                        ? synonymDue
                        : check == RenameCheck.ok
                            ? synonymHint(syn, typed, widget.count(typed))
                            : null,
                    helperMaxLines: 4,
                  ),
                ),
                TagSuggestRow(
                    controller: _ctrl,
                    focusNode: _focus,
                    lookup: _suggest,
                    onCompleted: () => _change(widget.tag, _ctrl.text.trim())),
              ]),
            ),
          ),
        ],
      ),
      actions: [
        TextButton(
            onPressed: () => Navigator.pop(context),
            child: const Text('Close')),
        FilledButton(
            onPressed: check == RenameCheck.ok ? add : null,
            child: const Text('Add')),
      ],
    );
  }
}
