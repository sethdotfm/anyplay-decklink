"""Protocol 1.0 of ADR 0013 from end to end, against the built helper with its fake cards.

Usage: test_protocol.py <helper> [--part N/M] [unittest arguments]
`--part` runs one of M equal parts, so that CTest can run them side by side.
Uses only the pipe, the exit code, the shared memory and the log, as AnyPlay does. It has its own
copy of the layout and of the sample rule, so a change of the helper alone cannot pass.
"""
import ctypes
import json
import mmap
import os
import queue
import struct
import subprocess
import sys
import threading
import time
import unittest
import zlib

HELPER = sys.argv.pop(1)
PART = None
if sys.argv[1:2] == ["--part"]:
    PART = tuple(int(n) for n in sys.argv[2].split("/"))
    del sys.argv[1:3]
WINDOWS = sys.platform == "win32"
WAIT = 20

DEVICE_KEYS = {"id", "name", "input", "output", "key_fill", "modes", "audio_channels"}
MODE_KEYS = {"id", "width", "height", "fps_num", "fps_den", "interlaced"}
OPENED_KEYS = {
    "type", "role", "shm", "width", "height", "fps_num", "fps_den", "audio_channels",
    "sample_rate",
}


class Helper:
    def __init__(self, *flags, hello=True):
        self.process = subprocess.Popen(
            [HELPER, *flags],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.events = queue.Queue()
        self.log = queue.Queue()
        self.readers = [
            threading.Thread(target=self._read, args=pair, daemon=True)
            for pair in ((self.process.stdout, self.events), (self.process.stderr, self.log))
        ]
        for reader in self.readers:
            reader.start()
        self.first = self.next()
        if hello:
            self.send("hello", version={"major": 1, "minor": 0}, app="test")

    @staticmethod
    def _read(stream, to):
        for line in stream:
            to.put(line)
        to.put(None)

    def raw(self, data):
        self.process.stdin.write(data)
        self.process.stdin.flush()

    def send(self, type_, **fields):
        self.raw(json.dumps({"type": type_, **fields}).encode() + b"\n")

    def next(self, timeout=WAIT):
        """The next event, or None at the end of the pipe. Each one is one line of JSON."""
        line = self.events.get(timeout=timeout)
        if line is None:
            return None
        assert line.endswith(b"\n") and b"\r" not in line and len(line) <= 64 * 1024, line[:200]
        return json.loads(line)

    def expect(self, type_, **fields):
        """The next event of this type with these fields. Fails on an `error` that is not wanted."""
        end = time.monotonic() + WAIT
        while time.monotonic() < end:
            e = self.next()
            assert e is not None, f"the helper ended before {type_}"
            if e["type"] == type_ and all(e[k] == v for k, v in fields.items()):
                return e
            assert e["type"] != "error" or type_ == "error", e
        raise AssertionError(f"no {type_} {fields}")

    def played(self):
        """One frame that the fake output put on air: index, CRC, samples, first, last sample."""
        words = self.log.get(timeout=WAIT).split()
        assert words[0] == b"played", words
        return int(words[1]), int(words[2], 16), int(words[3]), int(words[4]), int(words[5])

    def end(self):
        """Closes the pipe and returns the exit code."""
        try:
            self.process.stdin.close()
        except OSError:
            pass
        try:
            return self.process.wait(WAIT)
        finally:
            self.process.kill()
            for reader in self.readers:
                reader.join(WAIT)
            self.process.stdout.close()
            self.process.stderr.close()


class Shared:
    """The side of AnyPlay of the shared memory. Opens the name and never makes it."""

    def __init__(self, opened):
        name, size = opened["shm"]["name"], opened["shm"]["size"]
        if WINDOWS:
            kernel = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel.OpenFileMappingW.restype = ctypes.c_void_p
            kernel.OpenFileMappingW.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_wchar_p]
            kernel.CloseHandle.argtypes = [ctypes.c_void_p]
            handle = kernel.OpenFileMappingW(6, 0, name)
            if not handle:
                raise FileNotFoundError(name)
            self.map = mmap.mmap(-1, size, tagname=name)
            kernel.CloseHandle(handle)
        else:
            import _posixshmem

            fd = _posixshmem.shm_open(name, os.O_RDWR, mode=0)
            try:
                assert os.fstat(fd).st_mode & 0o077 == 0, "other users can read the pictures"
                self.map = mmap.mmap(fd, size)
            finally:
                os.close(fd)
        magic, layout, self.slots, self.picture, self.audio, self.channels = struct.unpack_from(
            "<4s5I", self.map, 0
        )
        assert (magic, layout) == (b"APDL", 1), (magic, layout)
        assert size == 64 + self.slots * (self.picture + self.audio), size
        assert self.picture == opened["width"] * opened["height"] * 4
        assert self.channels == opened["audio_channels"]
        assert opened["sample_rate"] == 48000
        self.num, self.den = opened["fps_num"], opened["fps_den"]
        assert self.audio == -(-48000 * self.den // self.num) * self.channels * 4

    def get(self, offset):
        return struct.unpack_from("<Q", self.map, offset)[0]

    def set(self, offset, value):
        struct.pack_into("<Q", self.map, offset, value)

    written = property(lambda s: s.get(24), lambda s, v: s.set(24, v))
    read = property(lambda s: s.get(32), lambda s, v: s.set(32, v))
    dropped = property(lambda s: s.get(40), lambda s, v: s.set(40, v))

    def samples(self, n):
        return (n + 1) * 48000 * self.den // self.num - n * 48000 * self.den // self.num

    def offset(self, n):
        return 64 + n % self.slots * (self.picture + self.audio)

    def take(self):
        """The next captured slot: its counter, the picture and the samples of each frame."""
        end = time.monotonic() + WAIT
        while time.monotonic() < end:
            written, n = self.written, self.read
            if n >= written:
                time.sleep(0.001)
                continue
            if written - n > self.slots:
                self.dropped += written - 1 - n
                n = written - 1
            at = self.offset(n)
            data = self.map[at : at + self.picture + self.audio]
            self.read = n + 1
            if self.written - n >= self.slots:
                self.dropped += 1  # the writer may have reached this slot during the copy
                continue
            count = self.samples(n) * self.channels
            sound = struct.unpack_from(f"<{self.audio // 4}i", data, self.picture)
            assert not any(sound[count:]), "the rest of the audio is not silence"
            return n, data[: self.picture], sound[:count]
        raise AssertionError("no frame came")

    def put(self, picture, sound):
        """Writes one slot for the output. Stays inside the ring, as AnyPlay must."""
        end = time.monotonic() + WAIT
        while self.written - self.read >= self.slots:
            assert time.monotonic() < end, "the helper takes no frames"
            time.sleep(0.001)
        at = self.offset(self.written)
        self.map[at : at + self.picture] = picture
        self.map[at + self.picture : at + self.picture + 4 * len(sound)] = struct.pack(
            f"<{len(sound)}i", *sound
        )
        self.written += 1


def gone(opened):
    try:
        Shared(opened)
        return False
    except FileNotFoundError:
        return True


def grey_rows(shared, picture, width):
    """The grey level of each row. Checks that a row has one color and alpha 255."""
    rows = []
    for at in range(0, len(picture), width * 4):
        row = picture[at : at + width * 4]
        b, g, r, a = row[:4]
        assert b == g == r and a == 255 and row == row[:4] * width, row[:8]
        rows.append(b)
    return rows


def grey(index, row):
    """The full range level of the fake test pattern: luma 16 + (index + row) % 220."""
    return min(255, ((index + row) % 220 * 255 * 2 + 219) // 438)


class Protocol(unittest.TestCase):
    def helper(self, *flags, **options):
        h = Helper(*flags, **options)
        self.addCleanup(h.end)
        return h

    def open_input(self, h, mode="ty50", channels=2, device="fake0"):
        h.send("open_input", device=device, mode=mode, audio_channels=channels)
        opened = h.expect("opened", role="input")
        return opened, Shared(opened)

    def open_output(self, h, mode="ty50", key_fill=False, device="fake0"):
        h.send("open_output", device=device, mode=mode, key_fill=key_fill)
        opened = h.expect("opened", role="output")
        return opened, Shared(opened)

    # ---- version and pipe ----

    def test_hello_comes_first(self):
        h = self.helper(hello=False)
        self.assertEqual(h.first["type"], "hello")
        self.assertEqual(h.first["version"], {"major": 1, "minor": 0})
        self.assertIs(h.first["driver"], True)
        self.assertIn("anyplay-decklink", h.first["helper"])
        self.assertIs(self.helper("--no-driver").first["driver"], False)

    def test_another_major_version_is_refused(self):
        h = self.helper(hello=False)
        h.send("hello", version={"major": 2, "minor": 0}, app="test")
        e = h.expect("error", code="internal")
        self.assertIn("2", e["reason"])
        self.assertIsNone(h.next())
        self.assertEqual(h.process.wait(WAIT), 0)

    def test_newer_minor_version_and_unknown_messages_are_skipped(self):
        h = self.helper(hello=False)
        h.send("hello", version={"major": 1, "minor": 9, "x": []}, app="test", new=[{"a": None}])
        h.send("from_the_future", x=1)
        h.send("list_devices", added_later=True)
        self.assertEqual(h.next()["type"], "devices")

    def test_bye_and_end_of_the_pipe_end_the_helper(self):
        h = self.helper()
        opened, _ = self.open_input(h)
        h.send("start")
        h.expect("status", state="running")
        h.send("bye")
        self.assertEqual(h.process.wait(WAIT), 0)
        if not WINDOWS:  # there the test's own map keeps the name
            self.assertTrue(gone(opened))
        h = self.helper()
        self.assertEqual(h.end(), 0)

    def test_closed_event_pipe_ends_a_running_helper(self):
        # As after a crash of AnyPlay, but with stdin still open.
        p = subprocess.Popen([HELPER], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL)
        self.addCleanup(p.kill)
        p.stdout.readline()
        p.stdin.write(b'{"type":"open_input","device":"fake0","mode":"ty50","audio_channels":2}\n'
                      b'{"type":"start"}\n')
        p.stdin.flush()
        opened = json.loads(p.stdout.readline())
        p.stdout.close()
        self.assertNotEqual(p.wait(WAIT), 0)
        self.assertTrue(gone(opened))
        p.stdin.close()

    def test_damaged_and_long_lines_do_not_end_the_helper(self):
        h = self.helper()
        for bad in (b"not json\n", b"[]\n", b"{}\n", b'{"type":5}\n',
                    b'{"type":"open_input","device":"fake0"}\n',
                    b'{"type":"open_input","device":"fake0","mode":"ty50","audio_channels":-1}\n',
                    b'{"type":"' + b"x" * 70000 + b'"}\n'):
            h.raw(bad)
            self.assertTrue(h.expect("error", code="internal")["reason"])
        h.raw(b'\n  { "audio_channels" : 2, "mode":"ty\\u00350" ,"device": "fake0",'
              b' "type" : "open_input" }\r\n')
        h.expect("opened")

    # ---- cards ----

    def test_devices_report_what_each_card_has(self):
        h = self.helper()
        h.send("list_devices")
        devices = h.expect("devices")["devices"]
        self.assertEqual([d["id"] for d in devices], ["fake0", "fake1", "fake2"])
        for d in devices:
            self.assertEqual(set(d), DEVICE_KEYS)
            for m in d["modes"]:
                self.assertEqual(set(m), MODE_KEYS)
        self.assertEqual(devices[0]["name"], 'Fake DeckLink "Duo" \u00e9')
        self.assertEqual(devices[0]["modes"][2],
                         {"id": "Hi59", "width": 1920, "height": 1080, "fps_num": 30000,
                          "fps_den": 1001, "interlaced": True})
        self.assertEqual((devices[1]["input"], devices[1]["output"]), (False, True))

    def test_device_list_stays_inside_the_line_limit(self):
        h = self.helper("--many-devices")
        h.send("list_devices")
        self.assertGreater(len(h.expect("devices")["devices"]), 10)
        self.assertIn(b"The list is full", h.log.get(timeout=WAIT))

    def test_open_errors_have_a_code_and_plain_words(self):
        def code(h, type_, **fields):
            h.send(type_, **fields)
            e = h.expect("error")
            self.assertEqual(set(e), {"type", "code", "reason"})
            self.assertTrue(e["reason"].endswith("."))
            return e["code"]

        good = dict(device="fake0", mode="ty50", audio_channels=2)
        h = self.helper()
        self.assertEqual(code(h, "start"), "no_device")
        self.assertEqual(code(h, "set_mode", mode="ty50"), "no_device")
        self.assertEqual(code(h, "open_input", **{**good, "device": "gone"}), "no_device")
        self.assertEqual(code(h, "open_input", **{**good, "device": "fake1"}), "no_device")
        self.assertEqual(code(h, "open_input", **{**good, "mode": "none"}), "bad_mode")
        out = dict(device="fake1", mode="ty50", key_fill=True)
        self.assertEqual(code(h, "open_output", **out), "bad_mode")
        self.assertEqual(code(h, "open_output", **{**out, "device": "fake2"}), "no_device")
        self.assertEqual(code(self.helper("--no-driver"), "open_input", **good), "no_driver")
        self.assertEqual(code(self.helper("--in-use"), "open_input", **good), "in_use")

    def test_start_that_fails_reports_and_goes_back_to_idle(self):
        h = self.helper("--start-fails")
        self.open_input(h)
        h.send("start")
        h.expect("status", state="idle")
        h.expect("error", code="io")

    # ---- input ----

    def test_opened_has_the_fields_of_the_protocol(self):
        h = self.helper()
        opened, shared = self.open_input(h, "ty29", 3)
        self.assertEqual(set(opened), OPENED_KEYS)
        self.assertEqual((opened["fps_num"], opened["fps_den"]), (30000, 1001))
        self.assertEqual(opened["audio_channels"], 8)
        self.assertGreaterEqual(shared.slots, 2)
        self.assertEqual(self.open_input(h, "ty29", 0)[0]["audio_channels"], 0)
        self.assertEqual(self.open_input(h, "ty29", 64)[0]["audio_channels"], 16)
        self.assertEqual(self.open_input(h, "ty29", 2, "fake2")[0]["audio_channels"], 0)

    def test_no_frame_before_start_and_none_after_stop(self):
        h = self.helper()
        _, shared = self.open_input(h)
        time.sleep(0.3)
        self.assertEqual(shared.written, 0)
        h.send("start")
        h.expect("status", state="running", dropped=0)
        shared.take()
        h.send("stop")
        h.expect("status", state="idle")
        count = shared.written
        time.sleep(0.3)
        self.assertEqual(shared.written, count)
        # The same memory goes on after a second start.
        h.send("start")
        h.expect("status", state="running")
        shared.read = count
        self.assertEqual(shared.take()[0], count)

    def input_frames(self, mode, frames, count):
        h = self.helper()
        opened, shared = self.open_input(h, mode, 2)
        h.send("start")
        previous = None
        for i in range(count):
            n, picture, sound = shared.take()
            self.assertEqual(n, i)
            rows = grey_rows(shared, picture, opened["width"])
            for y, level in enumerate(rows):
                self.assertAlmostEqual(level, grey(i, y), delta=1)
            left, right = sound[::2], sound[1::2]
            self.assertEqual(len(left), shared.samples(i))
            if i == 0 and frames:  # one silent sample goes first at a rate with 1601.6 samples
                self.assertEqual((left[0], right[0]), (0, 0))
                left, right = left[1:], right[1:]
            for a, b in zip(left, right):
                self.assertEqual(b, a + 1)
                if previous is not None:
                    self.assertEqual(a, previous + 256, f"a gap in the sound at frame {i}")
                previous = a
        self.assertEqual(shared.dropped, 0)

    def test_input_pictures_and_sound_are_whole(self):
        self.input_frames("ty50", False, 60)

    def test_input_sound_is_whole_at_2997(self):
        self.input_frames("ty29", True, 45)

    def test_full_hd_input_at_5994_keeps_up(self):
        h = self.helper()
        opened, shared = self.open_input(h, "Hp59", 16)
        h.send("start")
        begin = time.monotonic()
        first = shared.take()[0]
        while shared.take()[0] < first + 60:
            pass
        rate = 60 / (time.monotonic() - begin)
        # A slow CI computer can lose frames. The rate still shows that frames flow.
        self.assertGreater(rate, 20)
        self.assertLess(rate, 90)

    def test_slow_reader_gets_the_newest_frame_and_the_drop_count(self):
        h = self.helper()
        opened, shared = self.open_input(h)
        h.send("start")
        shared.take()
        time.sleep(1)
        n, picture, _ = shared.take()
        self.assertGreater(n, shared.slots)
        self.assertAlmostEqual(picture[0], grey(n, 0), delta=1)
        dropped = shared.dropped
        self.assertGreaterEqual(dropped, n - 1)
        end = time.monotonic() + WAIT
        while h.expect("status", state="running")["dropped"] < dropped:
            self.assertLess(time.monotonic(), end)

    def test_status_comes_once_a_second(self):
        h = self.helper()
        self.open_input(h)
        h.send("start")
        h.expect("status", state="running")
        begin = time.monotonic()
        for _ in range(3):
            h.expect("status", state="running")
        self.assertGreater(time.monotonic() - begin, 1.5)
        self.assertLess(time.monotonic() - begin, 6)

    def test_frame_that_the_card_lost_is_counted(self):
        h = self.helper("--lose", "5")
        _, shared = self.open_input(h)
        h.send("start")
        self.assertEqual(h.expect("status")["dropped"], 0)
        for i in range(10):
            n, picture, _ = shared.take()
            self.assertAlmostEqual(picture[0], grey(i + (i >= 5), 0), delta=1)
        h.expect("status", state="running", dropped=1)

    def test_lost_signal_is_a_state_and_writes_no_frame(self):
        h = self.helper("--no-signal", "5:30")
        _, shared = self.open_input(h)
        h.send("start")
        h.expect("status", state="running")
        h.expect("status", state="no_signal")
        self.assertEqual(shared.written, 5)
        h.expect("status", state="running", dropped=0)
        for _ in range(5):
            shared.take()
        n, picture, _ = shared.take()
        self.assertEqual(n, 5)
        self.assertAlmostEqual(picture[0], grey(30, 0), delta=1)

    def test_card_that_goes_quiet_is_no_signal(self):
        h = self.helper("--silent-after", "3")
        self.open_input(h)
        h.send("start")
        h.expect("status", state="running")
        h.expect("status", state="no_signal")

    def test_timecode_comes_once_for_each_frame(self):
        h = self.helper()
        _, shared = self.open_input(h, "ty50")
        h.send("start")
        codes = [h.expect("timecode") for _ in range(60)]
        self.assertEqual(codes[0], {"type": "timecode", "hours": 1, "minutes": 0, "seconds": 59,
                                    "frames": 0, "drop_frame": False})
        total = [(c["minutes"] * 60 + c["seconds"]) * 50 + c["frames"] for c in codes]
        self.assertEqual(total, list(range(total[0], total[0] + 60)))
        self.assertGreaterEqual(shared.written, 60)

    def test_drop_frame_timecode_keeps_its_flag_and_numbers(self):
        h = self.helper("--drop-frame")
        self.open_input(h, "ty29")
        h.send("start")
        codes = [h.expect("timecode") for _ in range(32)]
        self.assertTrue(all(c["drop_frame"] is True for c in codes))
        at = [(c["minutes"], c["seconds"], c["frames"]) for c in codes]
        self.assertEqual(at[28:32], [(0, 59, 28), (0, 59, 29), (1, 0, 2), (1, 0, 3)])

    def test_source_without_timecode_sends_none(self):
        h = self.helper("--no-timecode")
        _, shared = self.open_input(h)
        h.send("start")
        for _ in range(5):
            shared.take()
        h.send("stop")
        types = set()
        while True:
            e = h.next()
            types.add(e["type"])
            if e.get("state") == "idle":
                break
        self.assertEqual(types, {"status"})

    # ---- mode change and close ----

    def test_set_mode_answers_with_new_memory_and_waits_for_start(self):
        h = self.helper()
        first, _ = self.open_input(h, "ty50", 8)
        h.send("start")
        h.expect("status", state="running")
        h.send("set_mode", mode="ty29")
        h.expect("status", state="idle")
        second = h.expect("opened", role="input", width=64, height=36, audio_channels=8)
        self.assertNotEqual(first["shm"]["name"], second["shm"]["name"])
        shared = Shared(second)
        time.sleep(0.2)
        self.assertEqual(shared.written, 0)
        h.send("start")
        self.assertEqual(len(shared.take()[1]), 64 * 36 * 4)

    def test_wrong_mode_leaves_the_open_card_running(self):
        h = self.helper()
        _, shared = self.open_input(h)
        h.send("start")
        shared.take()
        h.send("set_mode", mode="none")
        h.expect("error", code="bad_mode")
        for _ in range(shared.slots * 2):
            shared.take()

    def test_close_frees_the_memory_and_the_helper_stays_up(self):
        h = self.helper()
        h.send("open_input", device="fake0", mode="ty50", audio_channels=2)
        opened = h.expect("opened")
        h.send("close")
        h.send("start")
        h.expect("error", code="no_device")
        self.assertTrue(gone(opened))
        self.open_output(h)

    @unittest.skipIf(WINDOWS, "the name goes with the process there")
    def test_kill_leaves_no_memory_behind_once_the_map_is_in_use(self):
        h = self.helper()
        opened, shared = self.open_input(h)
        h.send("start")
        shared.take()
        end = time.monotonic() + WAIT
        while not gone(opened):
            self.assertLess(time.monotonic(), end)
            time.sleep(0.05)
        shared.read = shared.written
        shared.take()  # the map still works without the name
        h.process.kill()

    # ---- output ----

    def test_output_plays_each_slot_in_order(self):
        h = self.helper()
        opened, shared = self.open_output(h, "ty29", key_fill=True)
        self.assertEqual(set(opened), OPENED_KEYS)
        self.assertEqual(opened["audio_channels"], 16)
        want, position = {}, 1
        def frame(i):
            nonlocal position
            picture = bytes((i + 1, y, 7, 200) [k] for y in range(36) for _ in range(64)
                            for k in range(4))
            sound = [(position + s) * 256 + c for s in range(shared.samples(i))
                     for c in range(16)]
            position += shared.samples(i)
            want[zlib.crc32(picture)] = i
            shared.put(picture, sound)
        for i in range(shared.slots):  # a full ring before the start loses nothing
            frame(i)
        h.send("start")
        h.expect("status", state="running")
        seen, sound_end = [], None
        for i in range(shared.slots, 30):
            frame(i)
        while len(seen) < 30:
            index, crc, samples, first, last = h.played()
            i = want[crc]
            self.assertEqual(samples, shared.samples(index))
            if seen and seen[-1] == i:
                continue  # this test was too slow to write, so the picture stayed on air
            seen.append(i)
            if index == i and i:
                self.assertEqual(first, sound_end + 256, "a gap in the sound")
            sound_end = last
        self.assertEqual(seen, list(range(30)))
        self.assertEqual(shared.dropped, 0)

    def test_output_is_black_and_silent_until_the_first_slot_and_holds_the_last(self):
        h = self.helper()
        _, shared = self.open_output(h)
        h.send("start")
        black = zlib.crc32(bytes(shared.picture))
        for _ in range(5):
            self.assertEqual(h.played()[1:], (black, 960, 0, 0))
        picture = bytes([10, 20, 30, 255]) * (96 * 54)
        shared.put(picture, [5] * 960 * 16)
        while (got := h.played())[1] == black:
            pass
        self.assertEqual(got[1:], (zlib.crc32(picture), 960, 5, 5))
        for _ in range(5):
            self.assertEqual(h.played()[1:], (zlib.crc32(picture), 960, 0, 0))

    def test_output_skips_to_the_newest_slot_and_counts_the_drop(self):
        h = self.helper()
        _, shared = self.open_output(h)
        picture = bytes([1, 2, 3, 4]) * (96 * 54)
        shared.map[shared.offset(19) : shared.offset(19) + len(picture)] = picture
        shared.written = 20
        h.send("start")
        self.assertEqual(h.played()[1], zlib.crc32(picture))
        self.assertEqual((shared.read, shared.dropped), (20, 19))
        h.expect("status", state="running", dropped=19)

    def test_output_frame_that_the_card_dropped_is_counted(self):
        h = self.helper("--lose", "3")
        self.open_output(h)
        h.send("start")
        h.expect("status", state="running", dropped=1)

    def test_output_only_card_opens_and_stops(self):
        h = self.helper()
        opened, _ = self.open_output(h, device="fake1")
        self.assertEqual(opened["audio_channels"], 2)
        h.send("start")
        h.played()
        h.send("stop")
        h.expect("status", state="idle")
        time.sleep(0.1)
        while not h.log.empty():
            h.log.get()
        time.sleep(0.2)
        self.assertTrue(h.log.empty())


def load_tests(loader, tests, _pattern):
    names = loader.getTestCaseNames(Protocol)
    if PART:
        names = names[PART[0] :: PART[1]]
        assert names
    return unittest.TestSuite(Protocol(name) for name in names)


if __name__ == "__main__":
    unittest.main(verbosity=2)
