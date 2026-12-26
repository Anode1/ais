# Syncing your AIS index across devices (no cloud)

AIS keeps everything as plain files in one index folder, so syncing needs no cloud account.
Every way to move an index between devices, and where each one exists:

| Channel | Where | Direction | Note |
|---|---|---|---|
| Sync by code (Sync > Host / Join; `--sync`) | CLI, web GUI, Android, iOS | two-way, one round | Built in, encrypted, same Wi-Fi. The phone scans the code with its camera. |
| One tag by code (Sync > Sync one tag; `--sync --just TAG`) | CLI, web GUI, Android, iOS | two-way, one round, adds only | The items under one tag, with someone else's device ([below](#one-tag-with-someone-else)). |
| One-way LAN (`--export --serve` / `--import <url>`) | CLI | one-way | The older form of the same exchange. |
| A file (Sync > Export / Import to a file) | web GUI, Android, iOS | either way, by hand | One `.aisb` file, the whole index, carried by email, a messenger or a drive ([below](#by-email-or-any-app-that-carries-a-file)). The CLI reads it too: `ais --import < FILE.aisb`. |
| A shared folder (Sync > Set a sync folder; `--sync-folder`) | CLI, web GUI, Android | two-way, at every open and change | The set-and-forget path. Syncthing or a mounted drive carries the folder. |
| Keep a copy in a folder / Restore from a folder | Android | copy out, restore back | Survives an uninstall. Not a sync. |
| Text (`--dump` / `--import < FILE`) | CLI | either way, by hand | Records only, no documents. |

Syncthing is a separate program, not part of AIS: install it on each device and it keeps
a chosen folder identical on all of them, in the background, over your own network or an
encrypted relay when the devices are apart. Open source, on Android, Linux, Windows, macOS.

## What an index holds (so you know what matters)

    store       real data, the SOURCE OF TRUTH (one record per line)
    tomb        real data: which records were deleted
    mts         real data: when each record was last edited on THIS device
                (so a delete made elsewhere cannot undo a later edit)
    sts         real data: which records have already survived a delete made
                elsewhere, so the other devices are told once and stop resending
    katt        real data: when a tag was put on a record that already existed,
                so re-adding a tag another device removed actually sticks
    ktomb       real data: which tags were taken off, so a removal propagates
    edits       real data: in-place value edits, so an edit reaches every device
                and an old copy of the value cannot bring the old text back
    synonyms    real data: which tags a search reads as one
    blobs/      real data: documents saved by `doc`
    version     on-disk format version (see below)
    next_id     rebuildable from store
    idx/, off   rebuildable from store (the search index)
    multi       rebuildable from store: ids carrying more than one value
    project     the default project key (`ais --project KEY`)
    lock        per-device, ephemeral: never sync this one
    foldsync    per-device: which shared folders THIS device syncs with (its own
                mount points, meaningless on another machine): never sync it
    syncfolder  per-device: the folder the app syncs with, written by the app
                (a second device would start syncing to the first one's path)
    syncid      per-device identity; it is copied by a whole-folder sync, which
                is why a cloned identity heals itself on the next folder pass
    foldmirror/ Android only: the app's private mirror of its sync folder,
                rebuilt at every pass

**Update every device before sharing one index folder between them.** `mts`, `sts`
and `katt` decide what a delete means, and an AIS older than 0.3.15 does not know
they exist: it would undo an edit you made on another device after that device's
delete, silently. So an index this version has opened is marked format v4, and an
older AIS refuses to open it and says to update instead. Nothing is damaged and
nothing is lost by that refusal: update the lagging device and it opens normally.

Simplest reliable rule: **sync the whole folder and ignore the per-device files.**
Everything else stays internally consistent because Syncthing keeps it identical on
both ends. In the folder's Ignore Patterns:

    lock
    foldsync
    syncfolder

## Built-in one-shot LAN sync (no setup)

For a quick copy or merge between two devices on the same Wi-Fi, AIS has this built in,
end-to-end encrypted, with nothing to install:

    # 1. On device A (the source), serve the index to one peer:
    ais --export --serve
    #    It prints a one-time token and the exact command to run on the other device, e.g.:
    #        ais --import http://192.168.1.5:8766 --token ad61d80ed83fbfe381eeac93768aa676

    # 2. On device B (the destination), run that printed command:
    ais --import http://192.168.1.5:8766 --token ad61d80ed83fbfe381eeac93768aa676

Device B pulls A's records and merges them: new values arrive, and deletions made on A
propagate to B (last writer wins, by timestamp). The transfer is encrypted (XChaCha20-Poly1305)
under a key derived from the one-time token, and the token itself never crosses the wire (the
client proves it knows it by answering a challenge), so a snoop or tamperer on the LAN gets only
ciphertext, and a wrong token is rejected before anything is merged. The server is single-shot: it serves one
pull, then exits. Run it the other way to also merge B's changes back into A.

The default port is 8766; pass one to `ais --export --serve PORT` to change it.

### Two-way in one round: `ais --sync`

To converge BOTH devices in a single connection (no running it twice), use
`--sync` instead of `--export`/`--import`:

    # 1. On the host device:
    ais --sync --serve
    #    prints, e.g.:  ais --sync http://192.168.1.5:8766 --token <token>

    # 2. On the other device, run the printed command:
    ais --sync http://192.168.1.5:8766 --token <token>

Both devices merge each other's records in one exchange, so neither is fixed as
"sender" or "receiver" (the merge is order-independent, so any device can sync
with any other). The one-way `--export`/`--import` above still work for a
deliberate one-directional copy. The mobile app's "Sync" button runs this same
`--sync` exchange (Host / Join).

### Pairing by scan (phone): no token typing

Typing a 32-character token is tedious. Instead, the hosting device can show the address
and token as a QR that encodes a link:

    ais://sync?host=192.168.1.5:8766&token=<token>

On the phone, scan that with the ordinary camera app. The phone recognizes the link, opens
AIS, and AIS asks you to confirm the sync (a link can come from anywhere, and syncing shares
this device's records) before it joins. The host waits five minutes for the join, then the
code expires; press "Show a code" again for a fresh one. The app bundles no QR scanner: your
phone's own camera does the reading, and AIS registers the `ais://` link. If you would
rather not scan, "Scan or type a code" also takes the address and code typed by hand, and the address
may be a NAME as well as a number, so `http://mylaptop.local:8766` works wherever
that name resolves (mDNS, your router's DHCP names, `/etc/hosts`). Android
resolves no mDNS names, so from an Android phone type the number.

Only a device that has AIS can open that link. For one that does not, "Get AIS on
the other device" on the same sheet shows a code for the README's Download section,
which any camera opens.

An address that is not on a home or office network (a number outside the private
ranges, or a name such as `example.com`) gets one more question, "Not on your
network", before anything is sent: the app and the browser version both ask, and
Cancel is the default. A sync with a device beside you never shows it.

#### From Windows

The Windows build hosts and joins exactly as Linux does: AIS from the Start menu (or
`ais-gui.exe` in the unzipped folder) opens the GUI, Sync is in its menu. The first Host asks Windows Defender Firewall to allow `ais.exe`
on private networks; say yes, or the phone cannot reach port 8766.

If you run the Linux build under the Windows Subsystem for Linux instead, hosting has
one catch: by default WSL2 sits behind its own
virtual network, so the address AIS puts in the code is WSL's internal one, and the phone
cannot reach it. Either of these fixes it:

    # A. Windows 11: give WSL the laptop's real address. In %USERPROFILE%\.wslconfig:
    [wsl2]
    networkingMode=mirrored
    #    then `wsl --shutdown` once. The code now works as on Linux.

    # B. Any Windows: forward the port to WSL (an Administrator PowerShell; the WSL
    #    address changes at each WSL restart, so repeat the first two lines then).
    $ip = (wsl hostname -I).Trim().Split(' ')[0]
    netsh interface portproxy add v4tov4 listenport=8766 listenaddress=0.0.0.0 connectport=8766 connectaddress=$ip
    netsh advfirewall firewall add rule name="ais sync" dir=in action=allow protocol=TCP localport=8766
    #    The QR still carries the WSL address, so do not scan it: on the phone use
    #    "Scan or type a code", type the laptop's Windows address (ipconfig: IPv4
    #    Address) with :8766, and the code shown beside the QR.

WSL1 shares the Windows network directly and needs neither.

This carries both the records (values, keys, deletions) and the `doc` blob FILES, so a
synced document opens on the peer. If two devices independently saved different documents
under the same name, both are kept (the incoming one lands beside the local one under a new
name, and its record is repointed). Limits today: it is LAN-only by design; for devices on
different networks, or for continuous background syncing, use Syncthing below.

## One tag with someone else

A whole-index sync makes two devices identical, which suits your own devices
and a family that shares one index. To hand a list or an address to another
person who uses AIS, sync one tag instead: each device receives what the other
has under that tag.

    # In the app or the browser version, on the device that shows the code:
    #   Sync & backup > Sync one tag, type the tag, Show a code.
    #   (Or Tags, the tag's menu, Sync this tag.)
    # On the other device: scan the code with the camera. Without a camera:
    #   Sync & backup > Sync one tag, type the same tag, Type the code, and
    #   enter the address and code shown beside it.

    # On the command line:
    ais --sync --serve --just travel
    ais --sync http://192.168.1.5:8766 --token <token> --just travel

Each device says how many of its items go before anything is sent. What it does
and does not do:

- **It only adds.** Nothing is deleted on either device. An item you deleted
  earlier stays deleted, and a tag you took off an item stays off, unless the
  other person saved that item after you did so.
- **Removals do not cross.** Crossing an item off here does not remove it
  there: a list kept level this way only grows.
- **A synonym does not come along.** The items under exactly the tag you typed cross.
- **Only that tag crosses.** An item arrives under the one tag; its other tags
  stay on the device they were on.
- **Locked items stay.** A password or other locked note is not sent.
- **An item with several links stays as it is.** If you both saved the same
  link and yours has more links attached, yours does not join the tag.
- **It is one round.** A later change stays where it was made until you sync
  the tag again. An item edited on one device then arrives beside the old text
  on the other, as a second item, and the old text does not come back to the
  device that edited it.
- **Both devices name the same tag.** With a different tag, or with an ordinary
  Sync on one side, the two do not connect and nothing is sent. A tag in
  another case is the same tag (`Shop`, `shop`). With a device on 0.3.48 or
  older that holds for the letters A to Z only: type the tag in small letters
  on both.
- A `due:` tag cannot be synced this way.

For a one-time handover, put a new tag on the items first (`for-alex`) and sync
that tag: a tag neither of you has used carries nothing else with it.

## Syncthing setup

    # 1. Install on both devices
    #    Linux computer:   apt install syncthing   (then run: syncthing)
    #    Windows / macOS:  https://syncthing.net  (SyncTrayzor wraps it on Windows)
    #    Android phone:    "Syncthing-Fork" from F-Droid or Play (the maintained app)

    # 2. Pair the two devices (one time)
    #    Computer: open http://127.0.0.1:8384, Actions -> Show ID (a QR code).
    #    Phone: Add Device, scan that code. Accept the prompt on the computer.
    #    They can now see each other.

    # 3. Share the index folder (computer to computer; a phone is the section below)
    #    Add Folder, point it at your index (for example ~/.ais), give it a Folder ID
    #    like "ais-index", and on the Sharing tab tick the other computer. There,
    #    accept the offered folder and land it on that computer's index directory.

    # 4. Never sync the per-device files
    #    In that folder's settings, under Ignore Patterns, add these three lines
    #    (the same three as above):
    lock
    foldsync
    syncfolder

Done. An edit on one device now appears on the other within seconds on the same network.

### The phone

Android keeps apps out of each other's storage, so steps 3 and 4 do not apply to
a phone: the app never shares its index directory. It syncs through a shared
folder instead, the same protocol as `--sync-folder` below.

    # 1. Pair as above; make a folder on the phone (say Documents/ais) and share it
    #    with the computer in Syncthing.
    # 2. In the app: Sync > Set a sync folder, pick that folder. A pass runs at
    #    once, then at every open and after every change.
    # 3. Computer: ais --sync-folder /path/to/that/folder, by hand or from a timer.

Inside the app the folder is a storage grant, not a path, so each pass copies
the peers' bundles into a private mirror the engine can read, runs the ordinary
pass there, and writes the phone's own bundle back out. A folder that cannot be
listed any more (the grant revoked, the folder deleted) is reported as
unreadable, and a folder the app could not use is never remembered.

Sync > Keep a copy in a folder is a different thing: one file, `ais-backup.aisb`,
the whole index, refreshed after every change, for surviving an uninstall (see
[`USING.txt`](USING.txt)). It can land in the same Syncthing folder; the folder
pass ignores it, and Sync > Import from a file on a computer reads it.

## Sync through a shared folder (`--sync-folder`)

The alternative to sharing the whole index directory: each device drops a small
bundle of its own into one shared folder, and picks up everybody else's. The folder
can be a Syncthing folder, a mounted drive, a USB stick, or a cloud drive. Nothing
has to be reachable at the same moment, and devices never overwrite each other's
files.

    # on each device, whenever you like (a timer, a login script, or by hand)
    ais --sync-folder /path/to/shared/folder

The folder has to exist first. AIS will not create it, because a typo, or a drive
that is not plugged in, would otherwise become an empty directory that every run
reports as synced while nothing arrives.

For the same reason, a folder you have synced with before is checked for device
bundles. If it holds none at all, the run stops and says so, because the usual
causes are a drive that is not mounted and a folder that was emptied or replaced.
Look at the folder; if it is the one you want in its current state, run it again
with `-y`, and it will be accepted from then on.

A folder is identified by its path, not by the drive behind it, so the very first
run into a mount point whose drive is not attached writes into the empty directory
underneath and reports success. Plug the drive in before the first sync to that
folder.

If you run this from a timer or a login script, send its output somewhere you will
see it. The messages:

    no such folder                the path is wrong, or the drive is not plugged in
    not a folder                  the path is a file
    cannot read folder            permissions, or a dead network/cloud mount
    no device bundles in          synced here before, empty now: not mounted/emptied
    cannot write into             read-only or full: others will not see this device
    nothing could be read from    every bundle there is from a newer ais, or damaged

## By email, or any app that carries a file

For devices that share no network and no folder. On the phone, Sync > Export to a
file writes the whole index as one `.aisb` file and opens the share sheet, so any
app that takes a file can carry it. On the other device, Import merges it.

    # Phone to computer
    #   1. Phone: Sync > Export to a file, pick your email app, send it to yourself.
    #   2. Computer: save the attachment. In the web GUI (ais --serve), Sync > Import,
    #      and pick the file.

    # Computer to phone
    #   1. Computer: web GUI, Sync > Export. It downloads ais-export.aisb; attach it
    #      to an email to yourself.
    #   2. Phone: save the attachment to the phone (Downloads), then Sync > Import
    #      from a file, and pick it.

The import is the same merge as a live sync: new records arrive, deletions
propagate, and importing the same file twice changes nothing. One file carries
one direction; to bring both devices level, send one each way.

The file is not encrypted. Whoever can read the message can read every record
and document in it, and a mail server keeps its own copy. Records saved with `-e`
stay encrypted inside it. Send it only to yourself, and delete the message once
it is imported if the index holds anything private.

## Conflicts

As a single user you are almost always on one device at a time, so conflicts are rare.
If you do edit the same index on two devices while offline, Syncthing keeps both copies
and writes a file named like `store.sync-conflict-...`; reconcile by merging the store
(one record per line, built to merge).

## Other no-cloud options

    LocalSend / KDE Connect   one-shot manual transfer over Wi-Fi, no background daemon
    git over LAN or SSH       keeps history; push the index to your computer yourself
    USB cable (adb or MTP)    air-gapped, good for the first big copy

Avoid Bluetooth: it is slow and fiddly, and every option above uses Wi-Fi instead.
