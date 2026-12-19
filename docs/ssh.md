# SSH

A shell on the board and its files, over the network, encrypted and behind a
password.

```
$ ssh ulf@192.168.7.1
ulf@192.168.7.1's password:

ubiqos shell ready. Type 'help'.
ubiqos:/> ls
dev             <dir>
var             <dir>
```

```
ubiqos:/> key set ssh.password
value:
stored
ubiqos:/> key unlock
passphrase:
working
unlocked
sshd: listening on port 22
```

**Unlocking starts it**, when the store holds a password under `ssh.password`
and no sshd is running already. A locked board has neither the password nor
the host key, and unlocking is both the moment they appear and the moment
somebody is demonstrably present, which is the right condition for opening a
way in. `sshd &` by hand does the same thing on a board whose store was
unlocked earlier.

**A board with a key file starts it at boot**, because the store is opened
then with nobody there -- see [keys.md](keys.md#opening-at-boot-the-key-file).
That is a way in that opens without anybody present, and it is the reason the
key file is something to switch on rather than the default.

**It is seen on the network** while it runs: the board says by mDNS that it has
`_ssh._tcp` and `_sftp-ssh._tcp`, on the cable and the WiFi or Ethernet, so it is
in what lists a network's services, and `dns-sd -B _ssh._tcp` finds it. When sshd
ends it says that they are gone.

The key store must be unlocked, because both the password and the host key come
from it. A board that must answer SSH after a power cut therefore needs somebody
to type the passphrase first -- which is the same trade as everything else in
[keys.md](keys.md), and deliberate: a shell over the network should need a
decision.

## What it speaks

| | |
|---|---|
| key exchange | `mlkem768x25519-sha256`, and `curve25519-sha256` for older clients |
| host key | `ecdsa-sha2-nistp256` |
| cipher | `aes256-gcm@openssh.com`, both directions |
| authentication | `password`, checked in the kernel against the key store |
| channel | one session at a time on a connection: a shell, with the pty the client asks for, or the `sftp` subsystem |

One of each, because a second choice is a second thing to get wrong and every
OpenSSH client made this decade offers all four.

Mountain Duck and Cyberduck offer them too, through a library called sshj. They
want a MAC in common besides, so one is named, `hmac-sha2-256`; it is never used,
since the cipher does that itself.

**Not Ed25519**, which is what most people's keys are: mbedTLS has no Edwards
curves at all, so neither the host key nor a client key can be one.

**Post-quantum since 0.1.17.** OpenSSH 10 prefers `mlkem768x25519-sha256` and
warns about any connection without it -- "this session may be vulnerable to
store now, decrypt later attacks": a recording of today's session, opened by a
quantum computer later. sshd now offers it first. It is a hybrid: ML-KEM-768
and X25519 together, the shared secret being SHA-256 of both, so a weakness in
either still leaves the other. ML-KEM-768 is PQClean's clean implementation,
public domain, in `third_party/mlkem768/`; mbedTLS has none. The server only
ever encapsulates -- it never makes an ML-KEM key or decapsulates one -- and
checks the client's key as FIPS 203 asks before using it. It costs about 0.15
seconds a login and 12 kB of sshd. A client without it still gets curve25519.

**Not audited.** The cryptography underneath is mbedTLS and the randomness is
the chip's own generator, but the protocol around them is ours. Put it on your
own network; do not put it on the internet.

## Files

```
$ scp notes.txt ulf@fruit-jam.local:/sd/
$ sftp ulf@fruit-jam.local
$ sshfs ulf@fruit-jam.local:/sd ~/board
```

SFTP version 3, the one OpenSSH speaks, and so `sftp`, `scp` (which has been
SFTP underneath since OpenSSH 9) and anything else that does, with the same
password as the shell. Home is the root of the machine, where the shell also
starts: `/sd` is the card and `/tmp` the memory disk.

A file is never held whole. A client asks for 32 or 64 kB at a time; the answer
goes out as it is read from the card, and what is written goes to the card as
it arrives, through 16 kB -- or 4 kB on a board without the memory for that.

On the Fruit Jam, over the cable, a megabyte comes from the card at 220 kB/s and
goes to it at 117. Two copies at once are much slower: two of 200 kB, there and
back, take 15 seconds. The card is told of one file's new length each time the
other is written, and that takes it 0.2 seconds.

A file that has just been sent may be without its last moments if the power goes:
the card is told of its length after a quarter of a second of quiet, or every two
seconds while it goes on. `fsync` does it at once.

What FAT or the board does not do, and what happens instead:

- **Times are kept, to two seconds**, and `scp -p`, `put -p` and `rsync`-like
  programs set them. They need the board to know what time it is, which the
  network tells it; a file written before that, or before 19 Dec 2026 when none
  were kept, says the first of January 1980. `ls -l` on the board shows them.
  The card has what the clock on the wall said, as every FAT card does, and macOS
  reads a card with today's summer time: in its own slot a file from the other
  half of the year is an hour out there, and over this connection it is not.
- **Replacing a file by renaming another over it**, which is how editors save,
  is done in two steps: the old file is moved aside under `.old`, the new one
  takes its name, and only then does the old one go. The power going between the
  steps leaves both, under names that say which is which.
- **Shortening a file** to anything but nothing is done by copying what is
  kept, up to 256 kB.
- **No links, no owners, no permissions.** Setting a mode is accepted and does
  nothing, because refusing makes `scp -p` report an error for a file
  that arrived whole.
- **The files with passwords in them** -- `/sd/config.txt`, `/sd/wificfg.txt`
  and the key file -- can be replaced but not read, as from the shell.

If the card fails in the middle of an answer whose length has already been
promised, the session ends. There is no way to say "never mind" in SFTP, and a
short file that looks whole is worse.

## Several clients at a time

Four, each of them a shell or files. Every client has its own state and none of
them is waited for, so a copy does not hold up somebody's typing. It used to be
one, and a second `ssh` heard nothing at all until the first had gone.

A client costs about 14 kB while it is connected, and files 20 kB more, so a
board without PSRAM serves as many as it has room for, which may be one.

When there is no room for one more, those that have been quiet are asked whether
they are still there. One that does not answer in five seconds -- a Mac that was
closed, or carried away -- makes way; if all of them answer, the newcomer is
turned away at once. Nobody is dropped for being quiet alone.

Everybody does wait for a key exchange, 0.3 seconds of arithmetic at 150 MHz,
and for a file operation: one client's write is on the card before another's
key is looked at. On the Fruit Jam a key in a shell is answered in 30 ms, also
while a file is fetched from the board or sent to it, though in the second case it
can now and then be 0.7 seconds.

**No new keys in the middle of a session.** OpenSSH asks for them after 64 GB; a
client set to ask sooner (`RekeyLimit`) is told no and disconnected.

## Testing it without a board

`tools/sshd_host` builds the same source for a Mac against a UbiqOS that is only
a few hundred lines of C, and runs the machine's own `ssh`, `sftp` and `scp`
against it. See its README.

## The host key is derived, not stored

The store never hands a value back -- that is its whole promise -- so sshd
cannot keep a host key in it and read it out again. Instead the kernel derives
one: thirty-two bytes of HMAC over the key that opens the store, under the
label `ssh.hostkey`. The same board with the same passphrase gets the same host
key for ever, nothing is written to the card, and nothing stored is revealed.

`UBIQOS_KEY_OP_DERIVE` is that call, and `UBIQOS_KEY_OP_MATCH` is how the
password is checked: the candidate goes in, yes or no comes back, and sshd
never holds the real one.

**Change the passphrase and the host key changes with it**, and every client
will say the host key has changed. That is the price of not storing it.

## The shell is the ordinary shell

sshd implements no shell and no terminal. It asks the kernel for a two-way pipe
pair, gives one end to `sh` as descriptors 0, 1 and 2, and carries bytes
between the other end and the SSH channel. Everything the shell does -- line
editing, history, Ctrl-C, the prompt -- is its own.

Two things had to be true for that to work, and neither was at first:

**A terminal is bidirectional.** With one pipe each way, descriptor 2 could be
readable or writable but not both -- and `more` prints its prompt on descriptor
2 and reads the key from descriptor 2, on purpose, so that `cat x | more` does
not wait for the file to press a key. Over two pipes, `more` printed on the
board's own screen and waited for the board's own keyboard. `ubiqos_pipepair`
is the answer: two rings with their ends crossed, which is a socketpair, and
the nearest thing to a terminal that needs no new device.

**A newline is not a new line.** The console driver turns LF into CR LF; a pipe
does not. Output that looks right on the screen came out as a staircase over
the network until sshd did that translation itself, which is the one thing a
pty layer would have been needed for.

## When the window is resized

The client says so -- a `window-change` request with the new rows and columns
-- and there is no signal to send and no terminal driver to tell. So sshd puts
it into the shell's input **in band**, as exactly what a terminal answers when
asked its size: `ESC [ 8 ; rows ; cols t`. Everything downstream already knew
that sentence:

- the shell takes its width from it and redraws the line;
- curses turns a changed size into `KEY_RESIZE`, and Atto -- which had
  `resize-terminal` bound to it all along -- redraws to fit;
- `more` does not take it for a key and turn a page;
- the prompts that keep secrets drop it like any other escape sequence, which
  matters: before that filter existed, a resize during `key unlock` would have
  put `[8;40;130t` into the passphrase.

## What Ctrl-C does

What it does on the screen. sshd does not put the key into the shell's input:
it hands it to the kernel, which ends the command running in front -- a
`sleep 20000`, a long `fetch` -- the way the console driver does for the
board's own keyboard. A pipe pair has no driver of its own, so this is that
driver's one job done by the kernel instead.

When nothing is running in front, the key goes through as a key: at the
prompt the shell abandons the line, and `more` stops. A program that has taken
the key for itself -- Atto, through curses' `raw()` -- gets it too, which is
why `C-x C-c` and every other Emacs command with a Ctrl-C in it still work.

Closing the connection ends everything the session started, not only the
shell: an Atto left running in a window that was closed goes with it.

## What the debugging looked like

Worth writing down, because both wrong turns were the same mistake seen from
opposite sides.

The handshake completed, the client accepted the host key, and then said
`error in libcrypto` and hung up. A probe written here -- a minimal SSH client
in Python -- agreed: the signature did not verify. So the hunt was for a
difference in what the two sides hashed. There was none: the shared secret was
identical byte for byte, the exchange hash was identical, `d*G` on the board
matched `d*G` on the desktop, and mbedTLS verified its own signature. Two
thousand five hundred variations of the transcript were tried and none fitted.

**`ecdsa-sha2-nistp256` names a signature scheme, and a scheme includes its
hashing.** The message is the exchange hash H, and ECDSA hashes it before
signing: the signed digest is SHA-256(H). mbedTLS's `ecdsa_sign` takes a digest
that has already been made, so it must be given SHA-256(H) -- and it was being
given H. The signature was valid for a message nobody checks.

The Python probe made the mirror-image mistake: `cryptography`'s `verify()`
takes a *message* and hashes it, so feeding it H measured signatures over
SHA-256(H). Two errors that pointed at each other, and what broke the deadlock
was the one measurement that could not lie -- the board and the desktop
computing the same public key from the same private one.
