// help.dart -- the Help page: what the app is for and how to use it, for
// someone who arrived from the store listing and never saw the README.
// Static text, no engine. Every control it names ('Any tag', 'Keep a
// copy in a folder', ...) is a label or tooltip in main.dart: when one is renamed, the
// text here moves with it.
import 'package:flutter/material.dart';

const kSourceUrl = 'https://github.com/Anode1/ais';
// README's Download section: every store and the desktop builds on one page.
const kDownloadUrl = '$kSourceUrl#download';
const kPrivacyUrl = 'https://github.com/Anode1/ais/blob/main/PRIVACY.md';
const kIssuesUrl = 'https://github.com/Anode1/ais/issues';

// (title, body), the Android text. iOS differs where the app does: no share
// intake, no folder picker (Export / Import to a file instead), no sync folder.
const _whatAis = (
  'What AIS is',
  'Save things you want to find again. You save a link, a note, a file path or '
      'a password under tags you choose, and find it later by those tags. '
      'Everything stays on this phone as plain text. No account, no cloud, '
      'no ads.'
);

const _reminders = (
  'Reminders',
  'A tag like due:2027-04-15 makes a note due from that day. It then waits '
      'under Due at the top of Recent until you choose Done or Later from its '
      'menu. The calendar icon beside Tags writes the tag for you; a month, '
      'due:2027-04, or a year, due:2027, is a reminder too.'
);

const _find = (
  'Find',
  'Type one or more tags. Two tags find what has both.\n\n'
      'The Any tag chip finds what has either. The microphone takes tags by voice.\n\n'
      'Recent lists everything by date. Tags lists every tag you used.'
);

const _sets = (
  'Many items at once',
  'After a search, tap the result count and choose Delete all these items: '
      'every item found by its tags is deleted after you confirm, with Undo '
      'for 8 seconds; items found only by their text stay. On the Tags view a '
      "tag's menu has Rename tag and Remove tag; both keep the items."
);

const _synonyms = (
  'Synonyms',
  'If you file things sometimes under pass and sometimes under password, open '
      'the menu of pass on the Tags view, choose Synonyms and add password. A '
      'search for either then finds the items of both, and Delete all these '
      'items deletes both. Each item keeps its own tags. A full sync carries '
      'synonyms to your other devices, Sync one tag does not.'
);

const _projects = (
  'Projects',
  'A project is a tag you work in for a while. Make it the project, in a '
      "tag's menu on the Tags view, puts it in the search bar as a chip. A "
      'search then finds only its items, Recent lists only them, and every '
      'new note carries it. The X on the chip leaves the project. Search all '
      'items, under the results, runs one search without it.'
);

const _secrets = (
  'Secrets',
  'Turn on Lock with a password in the Add sheet and set a password. The text '
      'is stored encrypted and shown only after you type the password. '
      'Forget this password and the note is gone for good. A locked note holds '
      'about 6000 letters, fewer in other alphabets.'
);

const _links = (
  'Links from another app',
  "Menu, Import bookmarks takes a browser's bookmarks file, or the CSV that "
      'Pocket, Instapaper or Raindrop export. Each link is filed under its own '
      'tags and folder words plus one tag naming the source (pocket, bookmark), '
      'so the batch is found as one. Undo removes what the import added.'
);

const _oneTag = (
  'One tag with someone else',
  'Menu, Sync & backup, Sync one tag shares the items under one tag with '
      "another device; Sync this tag, in a tag's menu on the Tags view, does "
      'the same. Each device gets what the other has under that tag and nothing '
      'else. Nothing is deleted, and an item crossed off on one device is not '
      'removed from the other. Locked items are not sent. A new tag hands over '
      'a few chosen items.'
);

const helpSections = <(String, String)>[
  _whatAis,
  (
    'Save',
    'Tap Add. Type the text, then the tags you would think of later, '
        'separated by spaces. Example: tags "wifi guest", text the password. '
        'To save from another app, use its Share button and choose AIS.'
  ),
  _reminders,
  _find,
  _sets,
  _synonyms,
  _projects,
  _secrets,
  (
    'Keep a copy',
    'Uninstalling AIS deletes your notes. Menu, Sync & backup, Keep a copy in '
        'a folder refreshes a copy after every change. Restore from a folder '
        'on the empty start screen brings it back.'
  ),
  (
    'Other devices',
    'Menu, Sync & backup. Show a code on one device; on the other, point the '
        'camera at it and tap the link, or choose Scan or type a code and type '
        'what is under the code. The transfer goes directly between the two '
        'devices on the same Wi-Fi, encrypted. If the other one has no AIS '
        'yet, Get AIS on the other device shows a code for the download page. A sync folder (Syncthing, a '
        'cloud drive) works too.'
  ),
  _oneTag,
  _links,
];

const helpSectionsIos = <(String, String)>[
  _whatAis,
  (
    'Save',
    'Tap Add. Type the text, then the tags you would think of later, '
        'separated by spaces. Example: tags "wifi guest", text the password.'
  ),
  _reminders,
  _find,
  _sets,
  _synonyms,
  _projects,
  _secrets,
  (
    'Keep a copy',
    'Nothing here is in iCloud. Menu, Sync & backup, Export to a file saves a '
        'copy: keep it in Files or send it somewhere safe. Import from a file, '
        'or Import a backup file on the empty start screen, brings it back.'
  ),
  (
    'Other devices',
    'Menu, Sync & backup. Show a code on one device; on the other, point the '
        'camera at it and tap the link, or choose Scan or type a code and type '
        'what is under the code. The transfer goes directly between the two '
        'devices on the same Wi-Fi, encrypted. If the other one has no AIS '
        'yet, Get AIS on the other device shows a code for the download page.'
  ),
  _oneTag,
  _links,
];

class HelpPage extends StatelessWidget {
  // Injected so the page needs no plugin: the app passes its own URL opener.
  final void Function(String url) open;
  final bool ios;
  const HelpPage({super.key, required this.open, this.ios = false});

  @override
  Widget build(BuildContext context) {
    final cs = Theme.of(context).colorScheme;
    final tt = Theme.of(context).textTheme;
    return Scaffold(
      appBar: AppBar(title: const Text('Help')),
      body: SafeArea(
        child: ListView(
          padding: const EdgeInsets.fromLTRB(16, 8, 16, 24),
          children: [
            for (final (title, body) in (ios ? helpSectionsIos : helpSections)) ...[
              const SizedBox(height: 16),
              Text(title, style: tt.titleMedium),
              const SizedBox(height: 4),
              Text(body,
                  style: tt.bodyLarge?.copyWith(color: cs.onSurfaceVariant)),
            ],
            const SizedBox(height: 16),
            const Divider(),
            ListTile(
              contentPadding: EdgeInsets.zero,
              leading: const Icon(Icons.bug_report_outlined),
              title: const Text('Report a problem'),
              onTap: () => open(kIssuesUrl),
            ),
            ListTile(
              contentPadding: EdgeInsets.zero,
              leading: const Icon(Icons.code),
              title: const Text('Source code and documentation'),
              onTap: () => open(kSourceUrl),
            ),
            ListTile(
              contentPadding: EdgeInsets.zero,
              leading: const Icon(Icons.privacy_tip_outlined),
              title: const Text('Privacy policy'),
              onTap: () => open(kPrivacyUrl),
            ),
          ],
        ),
      ),
    );
  }
}
