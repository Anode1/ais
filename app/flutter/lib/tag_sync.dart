// tag_sync.dart -- the words and dialogs of a tag sync: the records under one
// tag, both ways, with one other device (embed.h, "tag sync"). The contract is
// one flow in the same words on all three front ends. Engine-less: the page
// passes the counts in, so every dialog here is pumpable in a widget test.
import 'dart:convert';

import 'package:flutter/material.dart';
import 'ais_ffi.dart' show TagSyncResult;
import 'main.dart' show TagSuggestRow;

const kTagRefused = 'One tag of at most 255 bytes: no space, comma or |, no '
    'leading -, and not a due: tag.';

/// The Dart copy of the engine's rule (ais_scope_key_ok), exactly: empty, over
/// 255 UTF-8 bytes, a space, tab, CR, LF, comma or '|', a leading '-', or a
/// due: tag (ASCII case folded) is refused, and nothing else.
bool tagSyncable(String tag) =>
    tag.isNotEmpty &&
    utf8.encode(tag).length <= 255 &&
    !tag.startsWith('-') &&
    !tag.contains(RegExp(r'[ \t\r\n,|]')) &&
    !_asciiLower(tag).startsWith('due:');

String _asciiLower(String s) => String.fromCharCodes(
    s.codeUnits.map((c) => c >= 0x41 && c <= 0x5A ? c + 0x20 : c));

/// [s] as one shell word, as the engine prints it (sync.c, shell_word): bare
/// when it holds only letters, digits, `_ . : @ % + = / -` or non-ASCII,
/// otherwise in single quotes with each `'` written as `'\''`.
String shellWord(String s) {
  final plain = s.isNotEmpty &&
      s.codeUnits.every((c) =>
          (c >= 0x61 && c <= 0x7A) ||
          (c >= 0x41 && c <= 0x5A) ||
          (c >= 0x30 && c <= 0x39) ||
          '_.:@%+=/-'.codeUnits.contains(c) ||
          c >= 0x80);
  return plain ? s : "'${s.replaceAll("'", "'\\''")}'";
}

/// The lines under a tag host's QR: the address, the code and the tag, then
/// the command a desktop peer pastes.
String tagHostDetail(String hostPort, String token, String tag) =>
    'http://$hostPort\ncode: $token\ntag: $tag\n\n'
    'desktop:  ais --sync http://$hostPort --token $token --just ${shellWord(tag)}';

/// A scanned ais://tag?host=IP:PORT&token=TOKEN&tag=TAG, its tag decoded.
typedef TagLink = ({String host, String token, String tag});

/// The parts of a tag link, or null when it is not one or is unusable (a part
/// missing, a tag no sync takes, a broken escape).
TagLink? parseTagLink(String link) {
  try {
    final uri = Uri.parse(link);
    if (uri.scheme != 'ais' || uri.host != 'tag') return null;
    final q = uri.queryParameters;
    final host = q['host'] ?? '', token = q['token'] ?? '', tag = q['tag'] ?? '';
    if (host.isEmpty || token.isEmpty || !tagSyncable(tag)) return null;
    return (host: host, token: token, tag: tag);
  } catch (_) {
    return null;
  }
}

/// The QR a tag host shows.
String tagLink(String hostPort, String token, String tag) =>
    'ais://tag?host=${Uri.encodeQueryComponent(hostPort)}&token=$token'
    '&tag=${Uri.encodeComponent(tag)}';

String _locked(int locked) => locked <= 0
    ? ''
    : locked == 1
        ? '\n\n1 locked item stays here.'
        : '\n\n$locked locked items stay here.';

/// [stay]: the tag's synonyms, whose items a tag sync leaves out.
String tagHostBody(String tag, int n, int locked, {List<String> stay = const []}) {
  final String head;
  if (n <= 0) {
    head = 'You have no items tagged $tag, so nothing goes from here. The other '
        "device's items tagged $tag come here, tagged $tag only. Nothing is "
        'deleted on either device.';
  } else {
    head = '${n == 1 ? '1 item tagged $tag goes' : '$n items tagged $tag go'} '
        'to the other device, and its items tagged $tag come here. They arrive '
        'tagged $tag only; other tags stay where they are. Nothing is deleted on '
        'either device. This is one round: an item crossed off here later is '
        'not removed there.';
  }
  return head +
      (stay.isEmpty ? '' : '\n\nThe items tagged ${stay.join(', ')} stay here.') +
      _locked(locked);
}

/// The joiner's confirm. [typed]: the user typed the tag (the pane), so the
/// first sentence says the host must show the same one; else a scanned link
/// offered it.
String tagJoinBody(String tag, String hostPort, int n, int locked,
    {bool typed = false}) {
  final lead = typed
      ? 'You typed the tag $tag; the other device ($hostPort) must show the same tag.'
      : 'The other device ($hostPort) offers the tag $tag.';
  final String rest;
  if (n <= 0) {
    rest = 'Its items tagged $tag come here, tagged $tag only. You have no items '
        'tagged $tag, so nothing goes from here.';
  } else {
    rest = 'Its items tagged $tag come here, and your '
        '${n == 1 ? '1 item tagged $tag goes' : '$n items tagged $tag go'} there. '
        'They arrive tagged $tag only; other tags stay where they are.';
  }
  return '$lead $rest Nothing is deleted on either device.${_locked(locked)}';
}

/// The sentence after a round that worked (code 0): arrived counts the new
/// items only; those already here that gained the tag are said apart.
String tagSyncDone(String tag, TagSyncResult r) =>
    'Synced $tag. ${r.arrived} arrived, '
    '${r.tagged > 0 ? '${r.tagged} of yours gained the tag, ' : ''}'
    '${r.sent} sent. Nothing was deleted.';

const kTagHostFailed =
    'No device joined. The other device needs the same tag and the code shown here.';
const kTagJoinFailed = "Couldn't connect. Check the address, the code and the "
    'tag: all three are shown on the other device.';

/// What a tag sync's outcome says, on the host or ([join]) the joiner.
String tagSyncReportText(String tag, TagSyncResult r, {required bool join}) {
  switch (r.code) {
    case 0:
      return tagSyncDone(tag, r);
    case 1:
      return 'Half done. Nothing was lost. Sync again to finish.';
    case 2:
      return 'Almost done. Sync once more to finish.';
    case -3:
      return "Couldn't start a sync. Try again in a moment.";
    case -1:
      if (join) return 'That address looks wrong. Use http://host:port.';
  }
  return join ? kTagJoinFailed : kTagHostFailed;
}

/// Host confirm: true on Show a code.
Future<bool> askTagHost(BuildContext context, String tag, int n, int locked,
        {List<String> stay = const []}) async =>
    await showDialog<bool>(
      context: context,
      builder: (ctx) => AlertDialog(
        scrollable: true,
        title: Text('Sync $tag?'),
        content: Text(tagHostBody(tag, n, locked, stay: stay)),
        actions: [
          TextButton(
              onPressed: () => Navigator.pop(ctx, false),
              child: const Text('Cancel')),
          FilledButton(
              onPressed: () => Navigator.pop(ctx, true),
              child: const Text('Show a code')),
        ],
      ),
    ) ==
    true;

/// Joiner confirm, before connecting: true on Sync TAG. Cancel, on the left,
/// is the default, as in askFarAddress. [typed] as in [tagJoinBody].
Future<bool> askTagJoin(BuildContext context, String tag, String hostPort, int n,
        int locked, {bool typed = false}) async =>
    await showDialog<bool>(
      context: context,
      builder: (ctx) => AlertDialog(
        scrollable: true,
        title: const Text('Sync one tag?'),
        content: Text(tagJoinBody(tag, hostPort, n, locked, typed: typed)),
        actions: [
          FilledButton(
              autofocus: true,
              onPressed: () => Navigator.pop(ctx, false),
              child: const Text('Cancel')),
          TextButton(
              onPressed: () => Navigator.pop(ctx, true),
              child: Text('Sync $tag')),
        ],
      ),
    ) ==
    true;

/// The "Sync one tag" pane: ('host' | 'join', tag), or null when dismissed.
/// [accepts] narrows the Dart rule further (a test's stand-in for a refusal).
Future<(String, String)?> askTagSync(BuildContext context,
        {String initial = '',
        required List<String> Function(String prefix) lookup,
        bool Function(String tag)? accepts}) =>
    showDialog<(String, String)>(
      context: context,
      builder: (_) =>
          _TagSyncPane(initial: initial, lookup: lookup, accepts: accepts ?? tagSyncable),
    );

class _TagSyncPane extends StatefulWidget {
  final String initial;
  final List<String> Function(String prefix) lookup;
  final bool Function(String tag) accepts;
  const _TagSyncPane(
      {required this.initial, required this.lookup, required this.accepts});
  @override
  State<_TagSyncPane> createState() => _TagSyncPaneState();
}

class _TagSyncPaneState extends State<_TagSyncPane> {
  late final _tag = TextEditingController(text: widget.initial);
  final _focus = FocusNode();
  bool _refused = false; // a button met a tag the engine refused

  @override
  void dispose() {
    _tag.dispose();
    _focus.dispose();
    super.dispose();
  }

  // A completion leaves a trailing space: the tag is the trimmed field.
  String get _typed => _tag.text.trim();

  void _go(String mode) {
    final t = _typed;
    if (t.isEmpty) return; // an empty field: nothing to do, nothing to say
    if (!tagSyncable(t) || !widget.accepts(t)) {
      setState(() => _refused = true);
      return;
    }
    Navigator.pop(context, (mode, t));
  }

  @override
  Widget build(BuildContext context) {
    final t = _typed;
    final bad = _refused || (t.isNotEmpty && !tagSyncable(t));
    return AlertDialog(
      scrollable: true,
      title: const Text('Sync one tag'),
      content: SizedBox(
        width: 320,
        child: Column(
          mainAxisSize: MainAxisSize.min,
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            TextField(
              controller: _tag,
              focusNode: _focus,
              autofocus: widget.initial.isEmpty,
              autocorrect: false,
              enableSuggestions: false,
              onChanged: (_) => setState(() => _refused = false),
              onSubmitted: (_) => _go('host'),
              decoration: InputDecoration(
                labelText: 'Tag',
                helperText:
                    'The same tag on both devices. Use a new one to hand over a few items.',
                helperMaxLines: 3,
                errorText: bad ? kTagRefused : null,
                errorMaxLines: 3,
              ),
            ),
            TagSuggestRow(
                controller: _tag,
                focusNode: _focus,
                lookup: widget.lookup,
                onCompleted: () => setState(() => _refused = false)),
          ],
        ),
      ),
      actions: [
        TextButton(onPressed: () => _go('join'), child: const Text('Type the code')),
        FilledButton(onPressed: () => _go('host'), child: const Text('Show a code')),
      ],
    );
  }
}
