# GUI conventions (web, Flutter, native desktop)

> This file is what the surfaces must LOOK like. How to drive and test them
> without a human clicking (headless browser, Flutter by deep link and
> keyboard, a real APK on an emulator) is `doc/dev/GUI_TESTING.md`.

One product across surfaces: the same vocabulary and order on the web GUI (`c/serve.c`),
the PWA (`app/index.html` + `app/app.css`, served when `$AIS_WEB` points at `app/`),
and the Flutter app (`app/flutter/lib/main.dart`).

THERE ARE TWO WEB PAGES, and forgetting the second one is how it drifts. `c/serve.c`
carries an embedded page (the default) and `app/` is a separate installable PWA over the
same `/api`. They fell out of step badly once: the PWA ended up unable to render a
document or a secret at all, printing `aisdoc:`/`aisc:` base64 as body text, with no way
to encrypt or reveal, while the embedded page did all three. A feature added to one and
not the other is a bug. The element ids and function names are deliberately IDENTICAL
across the two so ONE driver (`tests/gui/cdptest.c`) runs against both; keep them that
way, and `tests/gui/ui.sh` renders both.
Change a label in one, change it in all three.

## Vocabulary (LOCKED)
- The primary action **and** the first view are both labeled **Search** (not "Get", not
  "Recall"). The keyboard return key already renders "Search" (`TextInputAction.search`), so
  button + tab + keyboard all read the same. One word per concept.
- The three views, in this order: **Search · Recent · Tags** in the phone-shaped
  bottom nav (Flutter, `serve.c`, the PWA). The middle one IS the timeline: the
  view id, the API and the desktop app all call it `timeline`, and only the
  phone nav label reads "Recent", because the label sits under an icon in a
  32px slot and "Recent" is what a phone user reads there.
- The create action is **Add**.
- Internal identifiers may keep their original names (`recall` / `getbtn` / `ID_GET` /
  `ID_VRECALL` / `_view=='recall'` / `data-v=recall`); only the **display labels** must read
  "Search". Renaming internals is optional churn, out of scope.

## Layout
- **Phone (Flutter):** search header on top; the three views in a bottom `NavigationBar`;
  Add as a FAB.
- **Web (`serve.c`) and the PWA (`app/`):** same, bottom nav + Add FAB. On the
  desktops this is the GUI; the Windows launcher (`gui/win/`) only opens it and
  draws nothing of its own but a tray menu (Open AIS, Quit AIS).

## The project chip

One tag a front end keeps active: first in the search bar and in the Add
sheet's tag field, chosen from the Tags view only. Recent lists only its items,
a search is ANDed with it, a new item gets it, and it is kept per device and per
library. The engine sees an ordinary tag. The behaviour, gestures and words are
in [project-chip/SPEC.md](project-chip/SPEC.md), with a mock beside it.

## The Due group (the wording, LOCKED)

A record filed under `due:YYYY[-MM[-DD]]` is due from that day. Each front end
asks the engine on open (`/api/due`, `ais_embed_due`) and shows the rows at the
top of Recent as a group headed **Due**, in the day headers' style, built by the
same row code as every Recent row: same tap, same menu, the due key visible on
the tag line. The group is absent when nothing is due, scrolls with the list,
takes no focus, and has no tint, no animation and no badge. At most five rows
show; a sixth line, **N more due**, expands the group in place. The record
keeps its place in its own day group below, and the group ignores the project
chip: a record is due whatever the user is working in.

Two actions, in the row menu above "Edit tags" on any row whose tag line
carries an elapsed due key, both edits that sync: **Done** detaches that key,
with the delete snackbar's Undo window ("Done" with Undo, as "Deleted" has),
and **Later** opens the date picker and rewrites the key to the chosen day,
`due:YYYY-MM-DD`. No dismiss, no snooze that hides without editing, no "Done
all", no confirmation dialog. The engine side is in LAYOUT.md, "Reminders: the
due key".

## Editing a note where it is read (the wording, LOCKED)

**Edit text** turns the text on screen into a field in the same place, with
**Cancel** and **Save**; **Edit tags** is a separate dialog. In the app the text
is on the Details page: a pencil in its bar, and the row menu's Edit text opens
the page already editing. On the web pages the text is in the row itself, so
the row becomes the editor.

Unlock asks for the password in a field that can show it: the eye in the app,
**Show** and **Hide** on the web pages, which also say **Caps Lock is on** (a
phone's keyboard shows that itself). A wrong password stays in the field,
selected, under **Wrong password. Try again.** The keyboard is told not to
correct, learn or restyle a password, shown or not.

In the Add sheet **Lock with a password**, switched on, moves to the password
field, and the app scrolls the repeat field and the warning into view with it: a
phone's keyboard covers what the switch adds.

Until it is unlocked a note has no Copy, Share or Edit text.

A locked note edits once it is unlocked: Unlock shows the text in the same
place (the app opens Details for it), and from then on the note has every action
an ordinary one has. Save locks the
new text under the password that opened it, without asking again. The text is
never stored in the clear. A locked document (`aisc:@`, made by the CLI) has no
Unlock: it says **locked document. Open it with ais in a terminal.**

Every way out but Save (Cancel, Back, another view, another search, a scanned link
or a share arriving, the note deleted or marked Done from its other row) asks
**Discard your changes?** when the text differs. A link or a
share asks the same over a new item or a tag list with something typed in it. A
refused save keeps the editor open with the text in it. A sync's refresh of the
list waits while a note is edited or unlocked, or its password is being typed.

One locked note is open at a time, and its text and password are held only while
it is:

| Event | The note locks |
|---|---|
| Back, another view or search, another note unlocked or edited, the note deleted | at once |
| Another app or tab in front, the phone's screen off | after 2 minutes |
| On screen, no key, pointer or scroll | after 5 minutes |

The limits compare clock times, and again on return, since timers stall in the
background. They close an open password field too, with what is typed in it. A
limit that finds unsaved changes hides them and drops the password: the note reads
**locked, unsaved changes kept**, and Unlock puts the editor back with them. They
are in memory only. A save in progress is let finish: until it has, nothing leaves
the editor. Leaving the app while Unlock is working leaves the note locked.

While a locked note is open, or a password is asked for, the app keeps the screen
out of the app switcher (`FLAG_SECURE` on Android, which blocks screenshots too; a
cover on iOS). The note's editor turns off spelling, suggestions, keyboard
learning, autofill and smart punctuation where the platform allows, and Copy asks
Android not to preview it. Saving its tags leaves it unlocked.

## The due date helper (the wording, LOCKED)

The Tags field of the Add sheet and the field of the Edit tags dialog carry a
calendar icon at their right end, inside the field, as the password fields
carry the reveal eye: a suffix icon, no row of its own, label and tooltip
**Remind me on a day**. Tapping it opens the date picker Later uses
(`showDatePicker`, 2000 to 2100; the pages an `<input type=date>`) and writes
`due:YYYY-MM-DD` into the field as text: appended after a space in the Add
sheet, committed as a chip in Edit tags, as a typed token is. The user sees the
tag and may edit it; a month, `due:2027-04`, or a year, `due:2027`, is typed by
hand. If the field already holds a `due:DATE` tag the picker replaces it.
Cancelling the picker changes nothing. Nothing else: no second field, no
toggle, no date stored apart from the tag.

The app's Help, under the heading **Reminders** (the pages have no Help
page): "A tag like
`due:2027-04-15` makes a note due from that day. It then waits under Due at
the top of Recent until you choose Done or Later from its menu. The calendar
icon beside Tags writes the tag for you; a month, `due:2027-04`, or a year,
`due:2027`, is a reminder too."

## Untag vs delete-under (the wording, LOCKED)

`--untag KEY` and `--del-under KEY` are one keystroke apart and opposite in
consequence, so every surface states the difference in the same words rather
than relying on the command name: the safe one names the TAG, the destructive
one names the RECORDS and their count, and the destructive one lists what it
would take before asking and points at the safe one. On the web pages the pair
sits on each tag row (`/api/untag`, `/api/del-under`); the destructive path also
requires the tag name to be typed, because it destroys records that are not on
screen, while the safe one runs a 5s undo window instead of a modal (nothing
reaches the engine until it lapses). The app's Tags row has the safe one only
(`ais_embed_untag`), with the same 5s window; the app has no delete-under.

## Actions on a set

Three actions take a whole set and share one shape in all three front ends:
shown as done at once, Undo in a toast, and the engine told only when the
window closes or the user moves on.

| Action | Where | Engine | Undo |
|---|---|---|---|
| Remove tag | a Tags row's menu | `ais_untag_key` | 5 s |
| Rename tag | a Tags row's menu | `ais_rename_key` | 5 s |
| Delete all these items | the result count's menu, from 2 tag matches | `ais_del` per id | 8 s |

Delete all these items collects every id the search matches before it asks,
so the count in the question is the set that goes; items found only by their
text are not in it. The ids come from the paged recall and the tag counts from
the timeline of one tag. The rows of a search page get their tag lines from
one pass over the tags for the whole page (`ais_keys_of_ids`; the app through
`ais_embed_keys_many`): asked one row at a time, every tag's list was walked
per row, 0.97 s for a page of 100 on 3,000 items under 400 tags against 0.04 s
now. The app runs each of the three
off the UI isolate once no other isolate is writing and no dialog or page is
above the main one, with writes held back while it runs; and in place when the
caller cannot wait (a view change, a sync starting, the app leaving), which
holds the screen for the same seconds on a set of thousands.

## Synonyms

A Tags row's menu has Synonyms, and so has the menu of a search for one tag: a sheet
(the app: a dialog) with the tag's other names, a cross on each, and a field that adds
one; a tap on a suggestion adds it. A change is written at once and the sheet stays
open. Above the results of a search a line names the synonyms it read: "Also the items
tagged password." What reads synonyms as one tag, and what does not:

| One tag | The exact tag |
|---|---|
| a search, all tags or any | a Tags row's count |
| Recent and text search inside a project | Remove tag, Rename tag |
| Delete all these items, which names them: "found by pass (also password)" | Delete N items under a tag (web pages) |
| the count of items that also have other tags | Sync this tag |

The row of a tag with synonyms shows them after its name: "pass = password".
Renaming a tag gives the new name the old one's place among them; renamed to one of
them, the old name stays a synonym. A full sync carries them
(MERGE.md, "Synonyms").

## Reference shots

Both web pages, one index, one viewport (1024x820), `#timeline`:

| `c/serve.c` (embedded) | `app/` (PWA) |
|---|---|
| ![embedded page](../../screenshots/gui-web-embedded.png) | ![PWA](../../screenshots/gui-web-pwa.png) |

Regenerate against a throwaway index, never `~/.ais`:

    c/ais -f /tmp/ais-demo --init
    AIS_NO_OPEN=1 c/ais -f /tmp/ais-demo --serve 8801 &
    AIS_NO_OPEN=1 AIS_WEB=app c/ais -f /tmp/ais-demo --serve 8802 &
    tests/shot/shot.sh http://127.0.0.1:8801/#timeline screenshots/gui-web-embedded.png 1024x820
    tests/shot/shot.sh http://127.0.0.1:8802/#timeline screenshots/gui-web-pwa.png 1024x820

## History
The label drifted across surfaces (web/Flutter nav said "Search", the action button said
"Get", Win32 said "Recall"). Unified on **Search** for general-public clarity (avoids the
product-recall / MS-Recall ambiguity) and cross-platform consistency. Keep it that way.
