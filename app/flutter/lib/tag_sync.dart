// tag_sync.dart -- the words and dialogs of a tag sync: the records under one
// tag, both ways, with one other device (embed.h, "tag sync"). The contract is
// one flow in the same words on all three front ends. Engine-less: the page
// passes the counts in, so every dialog here is pumpable in a widget test.
import 'package:flutter/material.dart';
import 'ais_ffi.dart' show TagSyncResult;
import 'main.dart' show TagSuggestRow;

const kTagRefused = 'One tag: no space or comma, and not a due: tag.';

/// The cheap Dart copy of the engine's rule (ais_scope_key_ok), for the inline
/// message only: where an engine is open, its tag count is the answer.
bool tagSyncable(String tag) =>
    tag.isNotEmpty &&
    !tag.startsWith('-') &&
    !tag.contains(RegExp(r'[\s,|]')) &&
    !tag.toLowerCase().startsWith('due:');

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

String tagHostBody(String tag, int n, int locked) {
  final String head;
  if (n <= 0) {
    head = 'You have no items tagged $tag, so nothing goes from here. The other '
        "device's items tagged $tag come here. Nothing is deleted on either device.";
  } else {
    head = '${n == 1 ? '1 item tagged $tag goes' : '$n items tagged $tag go'} '
        'to the other device, and its items tagged $tag come here. Only this tag '
        'goes with them. Nothing is deleted on either device. This is one round: '
        'later changes stay where they are made.';
  }
  return head + _locked(locked);
}

String tagJoinBody(String tag, String hostPort, int n, int locked) {
  final lead = 'The other device ($hostPort) offers the tag $tag. Its items '
      'tagged $tag come here';
  final String rest;
  if (n <= 0) {
    rest = '. You have no items tagged $tag, so nothing goes from here.';
  } else if (n == 1) {
    rest = ', and your 1 item tagged $tag goes there.';
  } else {
    rest = ', and your $n items tagged $tag go there.';
  }
  return '$lead$rest Nothing is deleted on either device.${_locked(locked)}';
}

/// The sentence after a round that worked (code 0).
String tagSyncDone(String tag, TagSyncResult r) =>
    'Synced $tag. ${r.arrived + r.tagged} arrived, ${r.sent} sent. '
    'Nothing was deleted.';

const kTagHostFailed =
    'No device joined. The other device needs the same tag and the code shown here.';
const kTagJoinFailed = "Couldn't connect. Check the address, the code and the "
    'tag: all three are shown on the other device.';

/// Host confirm: true on Show a code.
Future<bool> askTagHost(BuildContext context, String tag, int n, int locked) async =>
    await showDialog<bool>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: Text('Sync $tag?'),
        content: Text(tagHostBody(tag, n, locked)),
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

/// Joiner confirm, before connecting: true on Sync TAG. Cancel is the default.
Future<bool> askTagJoin(BuildContext context, String tag, String hostPort, int n,
        int locked) async =>
    await showDialog<bool>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: const Text('Sync one tag?'),
        content: Text(tagJoinBody(tag, hostPort, n, locked)),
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
/// [accepts] is the engine's word on a tag where one is open.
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
