# Omajournal

![Omajournal's timeline and editor](docs/screenshot.png)

An encrypted journal for [Omarchy](https://omarchy.org). Write entries in Markdown, find them by day on
a calendar or in a timeline, and keep them unreadable to anyone without your passphrase.

- **Calendar:** a month at a time, with a dot on every day that has entries. Pick a day to read it.
- **Live formatting:** Markdown is styled as you type (headings, **bold**, *italic*, `code`, lists,
  quotes, links), with its marks dimmed. Ctrl+B, Ctrl+I and Ctrl+E toggle them. The file stays plain
  Markdown.
- **Tags:** add them with Ctrl+T, or write `#tags` in the text. The tag list beside the calendar narrows
  the timeline to one.
- **Where and when:** Ctrl+G records where you are, and Ctrl+D (or a click on the date) moves an entry to
  another day or time.
- **Writing font:** in Settings (Ctrl+,), pick the font entries are written in: the desktop's default,
  iA Writer Quattro, Duo or Mono, serif or monospace, with a size. Moving through the list previews each
  font in the editor. Only the editor changes; the entries stay plain Markdown.
- **Search:** Ctrl+F narrows the timeline to entries holding every word you type, whatever their case or
  accents, and highlights the matches. `from:claude` keeps what an agent wrote, and `from:me` your own.
- **Entries from AI agents:** Claude Code and other agents can add entries, and change the ones they
  added. Of yours, they read only the entries you share with them, one at a time (see
  [Agents](#agents)).

It follows the Omarchy theme, light or dark, Hyprland's window rounding, and the language picked under
Setup > Language, all live.

## Encryption

- Every entry is encrypted on its own with XChaCha20-Poly1305 (libsodium), under a master key that your
  passphrase unlocks through Argon2id. File names are random, so they give away no dates or titles.
- At setup you get a **recovery key**. It's the only way back in if you forget the passphrase. Keep it
  somewhere safe, such as a password manager or on paper.
- Locking saves the open entry, then wipes the key and every decrypted entry from memory. Nothing
  decrypted is ever written to disk. The journal locks on Ctrl+Shift+L, when the window closes, when
  the screen locks, before the computer sleeps, and after 5 minutes without input (Settings, Ctrl+,
  changes that or turns it off). If the entry can't be saved when it locks by itself, it waits in
  memory and is saved once you unlock.
- Text copied from the journal is marked secret, so Omarchy's clipboard history (which keeps copies on
  disk) and other clipboard managers that honour the mark skip it. Locking clears the clipboard if it
  still holds the journal's text.
- Omajournal turns off core dumps, so a crash can't write your entries to disk, and other programs
  running as you can't read its memory.
- **Not hidden:** how many entries there are, their sizes, and when files changed. The passphrase can't
  be reset without the recovery key: lose both and the journal is gone. Full-disk encryption is still
  worth having underneath.

The file format is in [docs/format.md](docs/format.md).

## Location

Ctrl+G asks the desktop where you are, through xdg-desktop-portal's Location portal, which uses
**GeoClue**. Install it with `omarchy-pkg-add geoclue` if Omajournal says location isn't available.
Depending on its setup, GeoClue may look nearby Wi-Fi networks up with an online location service. The
coordinates are stored only inside the encrypted entry. "Open in OpenStreetMap" sends them to
openstreetmap.org, and only when you choose it.

## Sync and backup

The journal is a plain folder (`~/Journal` unless you chose another) that holds only encrypted files,
so any tool can copy it without seeing what you wrote:

- **Sync between machines:** [Syncthing](https://syncthing.net) works well. Every entry is its own
  file, so two machines rarely touch the same one. The window follows what arrives while it's open.
  If the entry you're editing changes on another machine, it asks which version to keep before saving
  over either. If both machines changed an entry at once, Syncthing keeps the other one as a conflict
  copy: the entry says so, shows the copy beside a choice of which to keep, and deletes nothing until
  you choose.
- **Backups:** [restic](https://restic.net) or borg keep snapshots, so a deleted or damaged entry can
  be brought back. Syncing alone copies a mistake everywhere.

### Backing up with git

Git works as a backup too: every commit is a snapshot you can go back to. Make the journal folder a
repository once, and push it to a **private** repository on a host you trust:

```sh
cd ~/Journal
git init
git add .
git commit -m "Back up the journal"
git remote add origin git@github.com:you/journal.git
git push -u origin HEAD
```

After that, back up whenever you like:

```sh
cd ~/Journal && git add . && git commit -m "Back up the journal" && git push
```

Entries are saved in one step, so a commit never catches one half written, even with the window open.
Always keep `journal.key` in the repository along with the `e` folder: without it, nothing can read the
entries, not even your passphrase.

**Never push the journal to a public repository.** The entries stay encrypted, but anyone could
download them and try passphrase after passphrase on their own machine, for as long as they like, and
whatever was public once can't be taken back. Even a private repository is worth keeping in mind:

- **History keeps everything.** Deleted entries stay in old commits. So do old copies of `journal.key`,
  and each of those still opens the journal with the passphrase it had then. Changing a passphrase that
  leaked doesn't protect a repository someone has already copied.
- **Commits show when you wrote**, the same as file times do.
- **A strong passphrase is what keeps the backup safe**, wherever it ends up.

## Agents

AI agents such as Claude Code can write to the journal through a local
[MCP](https://modelcontextprotocol.io) server, `omajournal mcp`. An agent can add entries, and list,
read, edit and delete the ones it wrote. It can't read your entries or another agent's: each agent's
entries are encrypted to the journal and to that agent only, and the agent never holds your passphrase
or the key that opens your entries. It reads one of yours only when you share it.

Pair an agent once, in your own terminal (it asks for your passphrase):

```sh
omajournal agents pair claude
```

That gives the agent a key of its own in `~/.config/omajournal/agents/` and prints how to set it up.
Settings (Ctrl+,) does the same while the journal is open, under Agents, and removes agents too.
For Claude Code, that's:

1. Add the server, for every project:

   ```sh
   claude mcp add --scope user omajournal -- omajournal mcp --as claude
   ```

2. Let Claude use the journal's tools but not its files, in `~/.claude/settings.json`:

   ```json
   {
     "permissions": {
       "allow": ["mcp__omajournal__*"],
       "deny": [
         "Read(~/Journal/**)", "Edit(~/Journal/**)",
         "Read(~/.config/omajournal/**)", "Edit(~/.config/omajournal/**)",
         "Bash(omajournal:*)"
       ]
     }
   }
   ```

3. For the same rule on every command Claude runs, turn on Claude Code's sandbox too. Permission rules
   catch `cat` and the like but not, say, `grep -r` or a script. The sandbox applies to every project
   and needs `bubblewrap` and `socat`; check it with `/sandbox` in Claude Code:

   ```json
   {
     "sandbox": {
       "enabled": true,
       "failIfUnavailable": true,
       "filesystem": { "denyRead": ["~/Journal", "~/.config/omajournal"] }
     }
   }
   ```

   Claude Code starts MCP servers outside the sandbox, so `omajournal mcp` can still reach the journal for
   Claude while Claude itself can't.

`agents pair` prints these with your own journal's folder. For other agents it prints the server's
command and the JSON block most agents take for MCP servers; keep them out of the same two folders in
whatever way they limit files and commands.

Then ask the agent to write something, such as "add today's work to my journal". Its entries show its
name in the timeline and the editor. **Editing an agent's entry makes it yours:** it's re-encrypted with
your own entries, the agent can no longer read or change it, and it keeps a dim "claude · now yours"
mark.

**Sharing an entry with an agent.** Nothing of yours is shared until you say so, one entry at a time:
"+ Share" under an entry's date lists the agents you paired, and picking one lets it read that entry,
read-only, through `journal_list_shared` and `journal_read_shared`. The agent gets the entry's text,
date and tags, never where it was written. The copy follows your edits; × on "Shared with claude" takes
it back and deletes the copy. Removing an agent takes back everything shared with it.

| Command | Does |
|---|---|
| `omajournal agents pair NAME` | Give an agent a key and add it to the journal's list of agents |
| `omajournal agents list` | List the agents, with how many entries each has and how many of yours are shared |
| `omajournal agents remove NAME` | Stop an agent; its entries become yours, shares are taken back, and its key is deleted |

Names are lower case, such as `claude`, `codex` or `gemini`, and each agent has its own. The list of
agents is encrypted in the journal and syncs with it, so a pairing covers every computer the journal is
on. Each computer that runs the agent needs the agent's key file, though, which stays where it was made.

**What this protects, and what it doesn't.** The encryption keeps your entries from any agent. It
doesn't stop a program running as you from deleting files, which is what the Claude Code rules and
sandbox above are for. Any program that can read an agent's key file can act as that agent, which means
reading and changing that agent's own entries and nothing more. Install Omajournal from its package
(root-owned in `/usr/bin`) rather than in `~/.local/bin`, where anything running as you could replace it.

## Keyboard

| Keys | Action |
|---|---|
| Ctrl+N | New entry |
| Ctrl+S | Save now (entries also save on their own as you write) |
| Ctrl+F | Search entries (Down or Enter goes to the results, Escape closes) |
| Ctrl+B / Ctrl+I / Ctrl+E | Bold, italic, or code around the selection |
| Ctrl+T | Add a tag (Up/Down picks a suggestion) |
| Ctrl+G | Add where you are |
| Ctrl+D | Change the date and time |
| Ctrl+, | Settings (writing font, locking, agents) |
| Ctrl++ / Ctrl+- / Ctrl+0 | Larger, smaller, or usual-size text |
| Ctrl+1 | Go to the calendar |
| Ctrl+2 | Go to the timeline |
| Ctrl+3 | Go to the editor |
| ← → ↑ ↓ | In the calendar: move through the days (Enter opens one, Home goes to today) |
| PgUp / PgDn | In the calendar: previous or next month |
| ↑ ↓ | In the timeline: move through the entries |
| Enter | Edit the selected entry |
| Escape | From the editor back to the timeline |
| Ctrl+Z / Ctrl+Shift+Z | Undo / redo |
| Ctrl+Shift+L | Lock the journal |
| F1 | Show or hide the shortcuts |
| Ctrl+W / Ctrl+Q | Close or quit, locking first |

## Command line

`omajournal open` starts the window. Everything else is a command that needs no display, for scripts
and backups:

| Command | Does |
|---|---|
| `omajournal new [--text TEXT] [--tag T]... [--date YYYY-MM-DD] [--time HH:MM]` | Write an entry, from `--text` or stdin, and print its id |
| `omajournal list [--month YYYY-MM] [--tag T]` | List entries, newest first |
| `omajournal search WORDS... [--tag T]` | Find entries holding every word, with a snippet |
| `omajournal show ID` | Print an entry; the start of its id is enough |
| `omajournal export --decrypt DIR` | Write every entry as a Markdown file into a new or empty folder |
| `omajournal import DIR` | Add every `.md` file in a folder as a new entry |
| `omajournal passwd` | Change the passphrase |
| `omajournal agents pair\|list\|remove` | Manage the agents that write entries (see [Agents](#agents)) |
| `omajournal mcp --as NAME` | The MCP server an agent's host starts; needs no passphrase |

Each command asks for the passphrase on the terminal, with echo off. A script can give it on a file
descriptor instead with `--passphrase-fd N` (for `passwd`, the current passphrase on the first line and
the new one on the second); it is never read from an argument or the environment, where other programs
could see it. `--journal DIR` works on another journal, and `--json` prints a JSON object. Errors go
to stderr, and a failed command exits with 1.

```sh
omajournal new --tag work --text "Shipped the release."
pass show journal | omajournal list --month 2026-11 --json --passphrase-fd 0
```

`list`, `search`, `show` and `export` include agents' entries, marked with who wrote them.

**`export --decrypt` writes your entries unencrypted.** Anyone who can read that folder can read them,
so delete it when you're done. Exported files keep their front matter, so `import` brings back their
dates and tags; a file without front matter is dated by when it last changed.

## Building

```sh
bin/build                                 # into build/
bin/test                                  # build, then run the tests offscreen
build/omajournal open
cmake --install build --prefix ~/.local   # appear in the app launcher
```

It needs Qt 6 (base, declarative, svg, wayland), libsodium, and CMake.

## License

MIT. The build scripts, theme, and translator come from Omarchy's own apps.
