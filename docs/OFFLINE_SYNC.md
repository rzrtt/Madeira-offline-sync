# Offline play: Sync and Play online

Game details of a Steam game that Madeira Dock starts has an **Offline play**
section. It is for networks where JIT and Steam cannot be reached at the same
time: JIT needs LocalDevVPN, Steam may need another VPN, and iOS runs one VPN
at a time.

`env.MADEIRA_STEAM_OFFLINE_SYNC = 0` removes the section, and Play checks
Steam Cloud first again, as before.

## What can be prepared without Wine, and what cannot

| Needed for a start without a connection | Who makes it | Without JIT or Wine? |
| --- | --- | --- |
| The game's Steam Cloud saves on this device | Madeira's own Steam connection | Yes: **Sync** |
| Steam's launch configuration for the game | Madeira's own Steam connection | Yes: **Sync** keeps it in the library cache |
| The Steam sign-in Madeira hands to Valve's client | Madeira's sign-in (Keychain) | Kept as it is; the section shows until when it is valid |
| Steam's offline sign-in (offline logon ticket) and the cached licences | Valve's client, in an **online** logon inside Wine | No: only an online start makes it (`madeira-dock/docs/OFFLINE.md`) |

The offline sign-in belongs to the account, so one online start of any game is
enough for every installed game, until Steam lets it expire (Valve's client
decides that). A game whose program Steam prepares on its first start needs
one online start of its own.

Madeira does not renew the stored sign-in token itself: by community reports,
Steam renews it only over a signed-in client connection since 2025, and a
failed renewal could cost the sign-in. When it runs out, sign in again in
Settings › Steam.

## Sync

Sync uses Madeira's own Steam connection, as the start-up sync does: no JIT,
no Wine, any network or VPN that reaches Steam (LocalDevVPN is not touched).
It

1. waits for a sync of the same game that is already running;
2. syncs the game's Steam Cloud saves exactly like **Sync now** on the Steam
   Cloud page: one-sided changes are copied, replaced files are backed up to
   Files › Madeira › Steam Cloud Backups, and saves that changed on both sides
   are never copied without the user's choice;
3. asks Steam for the game's launch configuration and keeps it in the library
   cache, so Play does not ask Steam for it;
4. records when it ran and how it ended.

The record lives in `Application Support/Madeira/steam-offline-sync.json`, per
account (a SHA-256 of the account name, no name); signing out deletes it. Every
comparison with Steam Cloud updates it (the start-up sync and the Steam Cloud
page too): a comparison that finds the same saves on both sides marks the game
as synced.

## Play after a clean Sync

When the last comparison found nothing to download and nothing to decide,
Play does not wait for Steam Cloud: the check that failed with "Steam Cloud
could not be checked" on a network without Steam is skipped. A download or
upload that runs right now, or saves found to differ in this app run, still
show their usual alert. JIT is enabled as before (LocalDevVPN, the Madeira JIT
shortcut).

If Madeira's own connection could not reach Steam in this app run, in the last
15 minutes, and Valve's client has said before that it can log the account on
offline, the Dock start asks Valve's client for the offline logon straight
away (`MADEIRA_DOCK_OFFLINE=1`) instead of waiting for its online attempt to
fail. Otherwise the network path decides, as before, and the host still falls
back to offline after a failed connection. Log: `[dock-offline] ... override=`.

## Saves made offline

Every Dock start of the game marks its saves as possibly newer ("Saves waiting
for upload"). The next comparison that finds the cloud up to date clears it;
the next Sync uploads one-sided changes and asks about saves that changed on
both sides. When **Upload saves and close Madeira** fails (no connection), the
saves stay marked, and **Close Madeira, upload at the next sync** closes the
app without uploading.

## Play online (switch VPN)

1. Play online starts the game like Play: JIT first, through LocalDevVPN (and
   the Madeira JIT shortcut, which may already switch the VPN back).
2. Once the JIT pool is set up and the debugger has left, the starting screen
   waits before Wine starts: "JIT is ready. Switch your VPN now."
3. The user connects a VPN that reaches Steam and taps **Continue**. Madeira
   logs its own connection on for a moment (no client holds the account yet),
   syncs the game's saves as Sync does, and logs off again.
4. Wine starts, and Valve's client signs in online: it confirms the licence and
   saves its offline sign-in for later starts without a connection.

If the sync does not finish, the screen offers **Try again**, **Start without
syncing** or **Cancel**. Saves that differ are shown with **Use the Steam Cloud
saves**, **Keep this device's saves (replace the cloud's)** and **Start without
changing either**; the saves that get replaced are backed up first. Cancel ends
the start; the JIT pool is taken, so Madeira needs a restart before another
game. Log tags: `[steam-online]`, `[steam-offline]`.

## Artwork offline

Covers and store art that came over the network are kept in Application Support
(`madeira-covers/` for the library grid, `madeira-art-cache/` for the store
sections, the Steam list, the start screen, the launch curtain and the glow).
iOS does not clear these folders when storage runs low, so art seen once shows
offline and is not downloaded again. Both folders are left out of backups.
`madeira-art-cache/` keeps at most 400 MB (least recently used removed first)
and remembers a missing image (404) for a week. Folders an older build kept in
Caches move over once.
