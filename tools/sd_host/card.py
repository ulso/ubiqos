#!/usr/bin/env python3
"""The card driver's PIO program, run cycle by cycle against a card. See README.md.

card.py STREAM PIO_HEADER
"""
import binascii, multiprocessing, os, random, re, struct, subprocess, sys

STREAM, HEADER = sys.argv[1:3]
text = open(HEADER).read()


def program(name):
    body = re.search(r"uint16_t %s_program_instructions\[\] = \{(.*?)\};" % name, text, re.S).group(1)
    return [int(x, 16) for x in re.findall(r"^\s+0x([0-9a-f]{4}),", body, re.M)]


PROG, CLK = program("sd_cmd_or_dat"), program("sd_clk")
assert CLK == [0xD007, 0xC047], "the clock program is not the one modelled here"
WAITING = int(re.search(r"waiting_for_cmd (\d+)u", text).group(1))
WRAP_TO, WRAP_AT = (int(re.search(r"sd_cmd_or_dat_%s (\d+)" % w, text).group(1)) for w in ("wrap_target", "wrap"))


class StateMachine:
    """As much of one as the program uses: 32-bit autopull and autopush, shifting left."""

    def __init__(self, words):
        self.tx, self.rx = list(words), []
        self.pc, self.x, self.osr, self.osr_left = WAITING, 0, 0, 0
        self.isr, self.isr_n, self.delay, self.exec = 0, 0, 0, None
        self.out, self.drive = 1, False

    def step(self, pin, irq):
        if self.delay:
            self.delay -= 1
            return
        ins = PROG[self.pc] if self.exec is None else self.exec
        mine = self.exec is None
        op, pause, arg = ins >> 13, ins >> 8 & 31, ins & 255
        went = None
        if op == 0:                                         # jmp, always or x--
            cond = arg >> 5
            assert cond in (0, 2)
            if cond == 0 or self.x:
                went = arg & 31
            if cond == 2:
                self.x = (self.x - 1) & 0xFFFFFFFF
        elif op == 1:                                       # wait
            want, src = arg >> 7, arg >> 5 & 3
            assert src in (1, 2)
            if (pin if src == 1 else irq) != want:
                return
        elif op == 2:                                       # in pins
            n = arg & 31
            assert arg >> 5 == 0 and n == 1
            self.isr, self.isr_n = (self.isr << 1 | pin) & 0xFFFFFFFF, self.isr_n + 1
            if self.isr_n == 32:
                self.rx.append(self.isr)
                self.isr = self.isr_n = 0
        elif op == 3:                                       # out
            n = arg & 31
            if not self.osr_left:
                if not self.tx:
                    return
                self.osr, self.osr_left = self.tx.pop(0), 32
            assert n <= self.osr_left, "an out that runs off the end of a word"
            v = self.osr >> (32 - n)
            self.osr, self.osr_left = self.osr << n & 0xFFFFFFFF, self.osr_left - n
            dest = arg >> 5
            if dest == 7:
                self.exec = v
                if mine:
                    self.pc = WRAP_TO if self.pc == WRAP_AT else self.pc + 1
                return
            assert dest in (0, 1)
            if dest == 0:
                self.out = v & 1
            else:
                self.x = v
        elif op == 7:                                       # set
            dest, v = arg >> 5, arg & 31
            assert dest in (0, 1, 4)
            if dest == 0:
                self.out = v & 1
            elif dest == 4:
                self.drive = bool(v & 1)
            else:
                self.x = v
        else:
            raise AssertionError(f"instruction {ins:04x}")
        self.delay = pause
        if mine:
            self.pc = went if went is not None else WRAP_TO if self.pc == WRAP_AT else self.pc + 1
        else:
            self.exec = None
            if went is not None:
                self.pc = went


class Card:
    """Takes sectors off DAT0 and answers as the standard has it: two clocks after
    the end bit the answer begins, and then the line is low while it is busy."""

    def __init__(self, busy, spoil=None, silent_from=None):
        self.busy, self.spoil, self.silent_from = busy, spoil, silent_from
        self.sectors, self.bits, self.say, self.gap, self.sent, self.stopped = [], None, [], [], 0, False

    def clock(self, line):
        """One rising edge: what the card sees, and what it drives from here, or None."""
        if self.say:
            return self.say.pop(0)
        if self.bits is None:
            if line == 0:
                self.bits = []
            return None
        self.bits.append(line)
        if len(self.bits) < 4096 + 16 + 1:
            return None
        bits, self.bits = self.bits, None
        i = self.sent
        self.sent += 1
        if self.stopped or (self.silent_from is not None and i >= self.silent_from):
            return None
        raw = int("".join(map(str, bits[:4112])), 2).to_bytes(514, "big")
        data, crc = raw[:512], struct.unpack(">H", raw[512:])[0]
        assert bits[-1] == 1, "no end bit"
        if binascii.crc_hqx(data, 0) != crc or i == self.spoil:
            self.say, self.stopped = [None, None, 0, 1, 0, 1, 1], True
        else:
            self.sectors.append(data)
            self.say = [None, None, 0, 0, 1, 0, 1] + [0] * self.busy(i) + [1]
        return self.say.pop(0)


def run(words, card, late, limit=120_000):
    """`late`: how many state machine cycles after its clock edge the card's output is seen."""
    sm, seen, fought = StateMachine(words), [None] * (late + 1), 0
    for t in range(limit):
        high = t % 2 == 0
        theirs = seen[0]
        pin = sm.out if sm.drive else theirs if theirs is not None else 1
        if sm.drive and theirs is not None and theirs != sm.out:
            fought += 1
        drive = seen[-1]
        if high:
            drive = card.clock(sm.out if sm.drive else 1)   # it does not listen to itself
        seen = seen[1:] + [drive]
        # The clock program sets the flag as the clock goes high and clears it as it
        # goes low, and either is seen a cycle later: so data changes on the way down.
        sm.step(pin, 0 if high else 1)
        if not sm.tx and sm.osr_left == 0 and sm.pc == WAITING and sm.exec is None and t > 100:
            return sm, fought, t
    return sm, fought, None


def answer(w):
    return int(subprocess.check_output([STREAM, "answer", f"{w:08x}"]))


def stream(data):
    out = subprocess.run([STREAM, str(len(data) // 512)], input=data, stdout=subprocess.PIPE, check=True).stdout
    return struct.unpack(f"<{len(out) // 4}I", out)


SOME = [random.Random(5).randbytes(2048), bytes(2048), b"\xff" * 2048, bytes(range(256)) * 8]


def good(late, k):
    rnd = random.Random(late * 10 + k)
    card = Card(lambda i: rnd.choice((0, 1, 5, 25, 26, 27, 28, 40, 3000)))
    sm, fought, t = run(stream(SOME[k]), card, late)
    said = [answer(w) for w in sm.rx]
    ok = t is not None and b"".join(card.sectors) == SOME[k] and said == [2] * 4 and not fought
    return ok, f"four sectors, data {k}, the card {late} cycles late", "" if ok else \
        f"answers {said} {[hex(w) for w in sm.rx]}, {fought} cycles of both driving, {len(card.sectors)} taken, at {sm.pc}"


def spoiled(late, k):
    card = Card(lambda i: 40, spoil=1)
    sm, fought, t = run(stream(SOME[0]), card, late)
    said = [answer(w) for w in sm.rx]
    return t is not None and said == [2, 5, 8, 8] and len(card.sectors) == 1, \
        f"the second does not arrive whole, the card {late} cycles late", f"answers {said}, at {sm.pc}"


def absent(late, k):
    sm, fought, t = run(stream(SOME[0][:512]), Card(None, silent_from=0), late)
    return t is not None and [answer(w) for w in sm.rx] == [8], "no card there", ""


def stuck(late, k):
    card = Card(lambda i: 10**6)
    sm, fought, t = run(stream(SOME[0]), card, late, 60_000)
    return t is None and len(sm.rx) == 1 and card.sent == 1, "a card that never lets go is sent no more", ""


if __name__ == "__main__":
    jobs = [(good, late, k) for late in range(4) for k in range(4)]
    jobs += [(spoiled, late, 0) for late in range(4)] + [(absent, 1, 0), (stuck, 1, 0)]
    multiprocessing.set_start_method("fork")
    with multiprocessing.Pool(6) as pool:
        done = [pool.apply_async(f, a) for f, *a in jobs]
        bad = 0
        for d in done:
            ok, what, more = d.get(60)
            bad += not ok
            print("ok   " if ok else "FAIL ", what, "" if ok else more, flush=True)
    print(f"{len(jobs) - bad} of {len(jobs)} passed")
    sys.exit(bad != 0)
