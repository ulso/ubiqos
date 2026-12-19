# sshd on a Mac

The source in `modules/sshd`, unchanged, built for this machine with the address
and undefined-behaviour sanitizers on, and tested with the `ssh`, `sftp` and
`scp` that are already here.

```
./build.sh /tmp/sshd-host
./test.py /tmp/sshd-host/sshd
```

`ubiqos_abi.h` and `host.c` are the UbiqOS it runs on. They are awkward where the
board is: FAT will not rename onto a file that exists, leaves old bytes in a gap
and cannot shorten a file; sockets give and take a little at a time and never
wait; memory is not zeroed; and the millisecond clock wraps five seconds in.

It needs no password of anybody's: the test makes one up for a server that only
listens on 127.0.0.1. What it cannot say is how fast the board is, how deep the
stack goes, or whether lwIP and the card behave as imagined here -- so it is
where a change is tried first, not last.

`test.py SSHD PART ...` runs only those parts; a part that fails says where its
server's log is.

`Sshj.java` does the same with another client's library, the one Mountain Duck and
Cyberduck use, where there is a Java and the jars: sshj, slf4j-api, asn-one and
Bouncy Castle's bcprov, bcpkix and bcutil. Mountain Duck carries all of them in its
`Contents/Resources`. `TEST_PASS` is the password, `SSHD_PASS` for the server.
