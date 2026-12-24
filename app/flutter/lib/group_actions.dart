// Words and checks for the actions on a whole set: Delete all these items
// (a search's results), Rename tag and Synonyms (a Tags row). Pure, so the tests run
// without an engine. The contract is mirrored by the web page and the PWA.

/// [s] as the engine folds a key (key_encode): Trip and trip, Рим and рим, tcp/ip
/// and tcp_ip are one tag. [s] may be several with a space between.
String foldKey(String s) => s
    .replaceAllMapped(RegExp(r'(^|\s)\.'), (m) => '${m[1]}_')
    .replaceAll(RegExp(r'[/\\]'), '_')
    .replaceAllMapped(
    RegExp('[A-Z\u00C0-\u012F\u0131-\u0239\u023B-\u023D\u023F-\u024F'
        '\u0370-\u052F\u1E00-\u1E9D\u1E9F-\u1EFF]'),
    (m) {
  final c = m[0]!.codeUnitAt(0);
  // Dart's own table is older than these: U+037F, and Cyrillic from U+0524
  if (c == 0x37F) return '\u03F3';
  if (c >= 0x524 && c <= 0x52F) return String.fromCharCode(c | 1);
  return m[0]!.toLowerCase();
});

/// Tags a search reads as one: each tag of a group -> the whole group. Read
/// from the engine's lines, one group a line.
typedef Synonyms = Map<String, List<String>>;

Synonyms synonymLines(String text) => {
      for (final l in text.split('\n'))
        if (l.isNotEmpty)
          for (final k in l.split(' ')) k: l.split(' ')
    };

/// The other tags of [tag]'s group.
List<String> synonymsOf(Synonyms syn, String tag) {
  final k = foldKey(tag);
  return [for (final o in syn[k] ?? const <String>[]) if (o != k) o];
}

/// The synonyms of [tags] that [tags] does not name.
List<String> otherSynonyms(Synonyms syn, Iterable<String> tags) =>
    ({for (final t in tags) ...synonymsOf(syn, t)}..removeAll(tags.map(foldKey)))
        .toList()
      ..sort();

/// The same as " (also password, pwd)"; '' when there are none.
String alsoSynonyms(Synonyms syn, Iterable<String> tags) {
  final o = otherSynonyms(syn, tags);
  return o.isEmpty ? '' : ' (also ${o.join(', ')})';
}

/// Whether [keys], a record's tags, hold [tag] or a synonym of it.
bool keysHold(String keys, String tag, [Synonyms syn = const {}]) {
  final all = {foldKey(tag), ...synonymsOf(syn, tag)};
  return foldKey(keys).split(RegExp(r'\s+')).any(all.contains);
}

/// How many distinct tags [sent] names, a group of synonyms being one.
int queryTagCount(String sent, [Synonyms syn = const {}]) => sent
    .split(RegExp(r'\s+'))
    .where((t) => t.isNotEmpty)
    .map(foldKey)
    .map((k) => syn[k]?.first ?? k)
    .toSet()
    .length;

/// The search as the confirm names it: "trip italy", "trip or italy" with the
/// any-tag switch on, and "trip or italy in work" for that inside a project.
/// The synonyms it reads too stand after it.
String queryWords(String sent,
    {required bool any, String scope = '', Synonyms syn = const {}}) {
  final tags = sent.split(RegExp(r'\s+')).where((t) => t.isNotEmpty).toList();
  // an any-tag search inside a project is sent without it and filtered after
  final inside = any && scope.isNotEmpty;
  return tags.join(any ? ' or ' : ' ') +
      (inside ? ' in $scope' : '') +
      alsoSynonyms(syn, [...tags, if (inside) scope]);
}

String nItems(int n) => n == 1 ? '1 item' : '$n items';

/// The body of "Delete N items?". [others] is how many of the N carry more
/// tags than the search names (0 leaves the sentence out); [textRows] says
/// items found by their text are on screen.
String deleteAllBody(int n, String query, {int others = 0, bool textRows = false}) {
  final b = StringBuffer(n == 1
      ? 'The 1 item found by $query is deleted here, and on your other devices at the next sync.'
      : 'The $n items found by $query are deleted here, and on your other devices at the next sync.');
  if (others == 1) b.write(' 1 of them also has other tags.');
  if (others > 1) b.write(' $others of them also have other tags.');
  if (textRows) b.write(' The items found by their text stay.');
  return b.toString();
}

/// "Couldn't delete K of N items.", or null when all N went.
String? deleteAllProblem(int went, int n) =>
    went >= n ? null : "Couldn't delete ${n - (went < 0 ? 0 : went)} of ${nItems(n)}.";

enum RenameCheck { ok, same, notOneTag }

/// May [typed] replace the tag [old]? The engine's rule (ais_rename_key): one
/// key of at most 255 bytes, no blank, comma or '|', no leading '-', and not
/// [old] itself after folding.
RenameCheck renameCheck(String old, String typed) {
  if (typed.isEmpty || foldKey(typed) == foldKey(old)) return RenameCheck.same;
  if (typed.startsWith('-') ||
      RegExp(r'[\s,|]').hasMatch(typed) ||
      typed.runes.any((r) => r == 0xa0 || r == 0x2028 || r == 0x2029) ||
      _utf8Length(typed) > 255) {
    return RenameCheck.notOneTag;
  }
  return RenameCheck.ok;
}

int _utf8Length(String s) {
  var n = 0;
  for (final r in s.runes) {
    n += r < 0x80 ? 1 : r < 0x800 ? 2 : r < 0x10000 ? 3 : 4;
  }
  return n;
}

const renameNotOneTag = 'One tag: no space, comma or |, and no leading -.';

/// "travel already has 12 items. The items tagged trip join them.", and when the
/// two are synonyms, that [old] still finds them. [count] null = no item has [to].
String? renameJoins(String old, String to, int? count, [Synonyms syn = const {}]) {
  final said = [
    if (count != null)
      '$to already has ${nItems(count)}. The items tagged $old join them.',
    if (synonymsOf(syn, old).contains(foldKey(to)))
      'A search for $old still finds its items.',
  ];
  return said.isEmpty ? null : said.join(' ');
}

/// Under the field of the Synonyms dialog, for a [typed] that is one tag:
/// how many items it has ([count] null = none), and who comes with it.
String synonymHint(Synonyms syn, String typed, int? count) {
  final k = foldKey(typed), o = synonymsOf(syn, typed);
  return (count == null ? 'No item is tagged $k yet.' : '$k has ${nItems(count)}.') +
      (o.isEmpty ? '' : ' Its synonyms come too: ${o.join(', ')}.');
}

const synonymDue = 'A due date has no synonyms.';

/// What the engine's answer to a change of synonyms means, null when it took it.
String? synonymProblem(int rc) => rc >= 0
    ? null
    : rc == -2
        ? 'At most 32 tags can be synonyms.'
        : "Couldn't save that.";

/// The ids on a recall page, in order ("id|value" lines). A record with
/// several links has a line for each, so its id repeats.
List<int> recallLineIds(String text) {
  final out = <int>[];
  for (final l in text.split('\n')) {
    final i = l.indexOf('|');
    final id = i > 0 ? int.tryParse(l.substring(0, i)) ?? 0 : 0;
    if (id > 0) out.add(id);
  }
  return out;
}

/// id -> how many tags, from timeline lines "id|ts|keys|value".
Map<int, int> timelineTagCounts(String text, [Synonyms syn = const {}]) {
  final out = <int, int>{};
  for (final l in text.split('\n')) {
    final a = l.indexOf('|');
    final b = a < 0 ? -1 : l.indexOf('|', a + 1);
    final c = b < 0 ? -1 : l.indexOf('|', b + 1);
    final id = a > 0 ? int.tryParse(l.substring(0, a)) ?? 0 : 0;
    if (id <= 0 || c < 0) continue;
    out[id] = queryTagCount(l.substring(b + 1, c), syn);
  }
  return out;
}

/// The set Delete all these items asks about, from the search's ids [found]
/// (repeats allowed) and the tag counts of the records under one tag.
/// [scoped]: keep only the ids [tagCounts] names (an any-tag search inside a
/// project). Returns the ids, each once, and how many carry more than [named]
/// tags (0 = not counted).
(List<int>, int) matchSet(List<int> found,
    {Map<int, int>? tagCounts, bool scoped = false, int named = 0}) {
  final seen = <int>{};
  final ids = <int>[];
  var others = 0;
  for (final id in found) {
    if (!seen.add(id)) continue;
    final n = tagCounts?[id];
    if (scoped && n == null) continue;
    ids.add(id);
    if (named > 0 && n != null && n > named) others++;
  }
  return (ids, others);
}

/// The most ids one ais_embed_keys_many call takes (AIS_EMBED_KEYS_MANY).
const keysManyMax = 512;

/// The engine's "id|keys" lines as a map. A line that is not that shape is
/// skipped, so its id is asked for one at a time.
Map<int, String> keysManyLines(String text) {
  final out = <int, String>{};
  for (final l in text.split('\n')) {
    final bar = l.indexOf('|');
    if (bar <= 0) continue;
    final id = int.tryParse(l.substring(0, bar));
    if (id == null || id <= 0) continue;
    out[id] = l.substring(bar + 1);
  }
  return out;
}
