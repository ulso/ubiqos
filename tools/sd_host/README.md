# Writing to the SD card, on a Mac

What `modules/sdlib` sends a card on the data line, laid out by the code the
board runs (`third_party/pico_sd_card/sd_write_stream.h`) and sent by the real PIO
program, run a cycle at a time against a card in Python that answers as the
standard says one does.

```
./run.sh /tmp/sd-host
```

Four sectors must arrive whole, with the card's answers read right, whether it is
busy for no time or for long and however late its output is seen; at no moment
may both ends drive the line. A sector that does not arrive whole must be
told from one that does, and so must a card that is not there. Takes five seconds
and wants only the SDK's `pioasm`, or the one `PIOASM` names.

It knows nothing of commands, of DMA or of what a real card does in practice.
