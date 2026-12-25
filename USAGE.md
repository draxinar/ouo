# Usage

## Local install

Install the build dependencies:

Debian/Ubuntu:
```
$ sudo apt-get install gcc make git
```

RHEL/Fedora:
```
$ sudo dnf install gcc glibc-devel make git
```

Clone the [rundir](https://github.com/draxinar/rundir) repository next to the source tree:

```
$ git clone https://github.com/draxinar/rundir.git ../.rundir
```

Build ouo:

```
$ make
```

Run ouo:

```
$ ./ouo
```

The server listens on port 2593 by default. Run `./ouo -help` for a list of options.

Connect with an Ultima Online client (versions 1.25.30 to 5.0.9.1) to port 2593.

## Server install

Install `zstd` as well, with which the backups are compressed, and `gdb`, which writes the stack trace of a crash. Debian and Ubuntu need `systemd-coredump` for that, too.

Install the server that you built above, which adds systemd units, helper scripts and a default environment file (`/etc/default/ouo`):

```
$ sudo make install
```

Create a system user for it, with the game data and a directory for the backups:

```
$ sudo useradd -r -s /usr/sbin/nologin -d /opt/ouo ouo
$ sudo git clone https://github.com/draxinar/rundir.git /opt/ouo/.rundir
$ sudo chown -R ouo:ouo /opt/ouo/.rundir
$ sudo install -d -o ouo -g ouo -m 700 /opt/ouo/backups
```

The rest of `/opt/ouo` belongs to root, who runs some of the scripts in it.

Enable and start the server:

```
$ sudo systemctl daemon-reload
$ sudo systemctl enable --now ouo.service ouo-backup.timer ouo-status.timer
```

The server auto-restarts on crash and logs a stack trace via the coredump service. It does not restart after a start that it refused (status 78): the log then names the file to mend. The backup timer archives the world and the accounts to `/opt/ouo/backups/` hourly, and `/opt/ouo/ouo-backup.sh` tells how to restore them. The status timer writes a `status.json` file every minute.

View logs:

```
$ sudo journalctl -u ouo -f
```

`sudo journalctl -t ouo-coredump -e` shows the stack trace of a crash.

To upgrade, pull and build the source, and install it. Then update the game data, which belong to the same version, while the server is stopped:

```
$ git pull && make
$ sudo make install
$ sudo systemctl daemon-reload
$ sudo systemctl stop ouo
$ cd /opt/ouo/.rundir
$ sudo -u ouo git fetch
$ sudo -u ouo git checkout --no-overlay origin/main -- . ':(exclude)uogolddemo/dyn*0.mul'
$ sudo -u ouo git reset -q origin/main
$ sudo systemctl start ouo
```

The world and the accounts stay. The other files of the repository are replaced, with your changes to them: `sudo -u ouo git status --short` names these before, and `sudo -u ouo git log --stat origin/main..` those that you have committed. `git pull` refuses to update a world that the server has saved, and `git stash` would take it away. A local install has its game data in `../.rundir`.

An older version of this guide had the source in `/opt/ouo/src`, where it belongs to `ouo`. Clone it anew into a directory of your own, since root runs its Makefile. Also install the tools named above, which that version left out.

Units in `/etc/systemd/system`, where a version from before 12 May 2026 put them, go before the new ones. Remove them before the `daemon-reload`: `sudo rm /etc/systemd/system/ouo*.service /etc/systemd/system/ouo*.timer`

Before you go back to an older version of the server, stop this one and check that the log ends in `shutdown complete`. If it does not, start and stop the server once more: an older one cannot finish a save that was interrupted. Also mend the lines of `access.list` that the log reports with `skipping`, since an older one deletes them. It has no remarks there: a player whose line you put behind a `#` gets in again, with a new account. Players who were trading at the stop miss what they had offered until this version runs again.

The server does not start without one of its game files, and logs `the server cannot start` with the name of the file. It does not start on a damaged world either, such as an index (`dynidx0.mul`) and data (`dynamic0.mul`) of two saves, and logs `the world cannot be loaded`. Go back to an archive then, or to the save before the last one, which lies beside the files: copy `dynidx0.bkp`, `dynamic0.bkp` and `resbank.bkp`, where there is one, over their `.mul` files.

Nor does it start when `access.list` is empty or gone and the world has characters, whose players would get new accounts without them. Put the file back from an archive. To give such a world new accounts, write a line into the file that starts with `#`.

For a new world, without characters, stop the server, remove `resbank.mul` and take the world of the repository again:

```
$ cd /opt/ouo/.rundir/uogolddemo
$ sudo -u ouo git checkout -- dynidx0.mul dynamic0.mul
```

## Privileged access

Accounts are stored in `../.rundir/access.list`, one line per account:

```
login salt_hex:hash_hex accountNum flags plevel [chatName]
```

The login may hold spaces: it ends before the first field with a colon. A chat nickname of up to 31 characters may follow the `plevel`. A line that starts with `#` is a remark, and longer text behind the `plevel` becomes one. An account that an older version made under a name with a `#` in front comes back when you give it another name there.

Accounts auto-create on first login, so to promote a user:

1. Have them log in once with the client to create the entry.
2. Edit the account's `flags` and `plevel` (both decimal).

   `flags` is a bitmask - add values to combine (e.g. `3` = banned + godmode):

| Value | Name         | Effect                 |
|-------|--------------|------------------------|
| 0     | -            | No flags               |
| 1     | ACCT_BANNED  | Login rejected         |
| 2     | ACCT_GODMODE | Sets `PlayerIsEditing` |

`plevel` is a single privilege level:

| Value | Role        | Effect                                          |
|-------|-------------|-------------------------------------------------|
| 0     | Player      | Default                                         |
| 1     | Counselor   | Sets `PlayerIsCounselor`                        |
| 2     | Game Master | Sets `PlayerIsCounselor` + `PlayerIsGameMaster` |

3. Reload the server, which drops no player but a banned one:

```
$ sudo kill -HUP $(pgrep -ox ouo)
```

The server also reads an edited file before it writes it, which it does at every new account or chat nickname, every 17 minutes and when it stops. It may read half of a text that comes in pieces: have a script edit a copy beside it, made with `cp -p`, and rename that over the file. A new name before the number and the credential of an account renames it, once no other account has that name. Stop the server first to change the number of an account, to take its nickname away, to delete it or to put a `#` before its line.

It writes a new file and renames it over the old one, and the file belongs to the server's user from then on. When it may not write the directory, or the file is mounted by itself or has an access control list, it writes over the old text, which a kill of the server in the middle can damage. The path may be a link to a file in another directory, which has to be there when the server starts.

The log tells which accounts an edit bans, or bans no more, and of new flags, privilege levels and passwords. An edit of an older copy may undo what another administrator has changed since. The server logs a line that it cannot use, such as one with a field missing, and leaves it in the file. It makes no new account by a name in it, or by the name in a remark that was the line of an account. Several words in front of the salt can be a remark and a name, so there it refuses each new name that their first words make and each that they end with: for `# lord british`, such names are `lord`, `british` and `ish`. A line that gives an account another number becomes a remark.

`plevel` and `flags` are applied in `Player_Login` and cleared on logout, so they affect every character on the account on every login. Already-connected users must disconnect and reconnect for a change to take effect. Two things happen at once: a ban ends the account's connections, and the God Client can switch god mode on only with the new `plevel`.

The `-gm` server flag auto-applies GameMaster + GodMode to every player at login, overriding access.list. Useful for local testing; do not use in production.

The `-test` server flag enables Test Center mode. Every player at login gets the `PlayerIsTestCenter` permission tier, which unlocks a small `.command` set (`.set`, `.set list`, `.where`, `.help`, `.resurrect`) for self-administration without granting full GM editing. New characters created while the server runs with `-test` receive a starter kit at creation time: 10000 gold in the bank box, plus a spellbook filled with all 64 spells and a bag containing 100 of each of the 8 standard reagents in the backpack. For full GM powers, use `-gm` instead; the two flags can be combined.
