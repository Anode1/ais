// Words and checks for the actions on a whole set: Delete all these items
// (a search's results) and Rename tag (a Tags row). Pure, so the tests run
// without an engine. The contract is mirrored by the web page and the PWA.

/// ASCII letters lowered, as the engine folds a key: Trip and trip are one tag.
String asciiLower(String s) {
  final b = StringBuffer();
  for (final c in s.codeUnits) {
    b.writeCharCode(c >= 0x41 && c <= 0x5a ? c + 0x20 : c);
  }
  return b.toString();
}

/// How many distinct tags a search names.
int queryTagCount(String sent) => sent
    .split(RegExp(r'\s+'))
    .where((t) => t.isNotEmpty)
    .map(asciiLower)
    .toSet()
    .length;

/// The search as the confirm names it: "trip italy", or "trip or italy" with
/// the any-tag switch on.
String queryWords(String sent, {required bool any}) => sent
    .split(RegExp(r'\s+'))
    .where((t) => t.isNotEmpty)
    .join(any ? ' or ' : ' ');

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
  if (typed.isEmpty || asciiLower(typed) == asciiLower(old)) return RenameCheck.same;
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

/// "travel already has 12 items. The items tagged trip join them."
String renameJoins(String old, String to, int count) =>
    '$to already has ${nItems(count)}. The items tagged $old join them.';
