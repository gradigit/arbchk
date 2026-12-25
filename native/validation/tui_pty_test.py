#!/usr/bin/env python3
"""Test terminal output parsing without spawning a subprocess."""

import unittest

from tui_pty import TerminalOutput


class TerminalOutputTest(unittest.TestCase):
    def test_split_row_commits_on_erase_and_frame_completes_on_its_end_mark(self):
        output = TerminalOutput()
        observed = []
        output.observer = lambda line, received: observed.append((line, received))
        patch = b"\x1b[?2026h\x1b[2J\x1b[2;1H\x1b[38;5;115m" + "코인".encode() + b"\x1b[0m \x1b[K"

        for received, byte in enumerate(patch[:-1]):
            output.feed(bytes([byte]), received)
            self.assertEqual(output.rows, {})
            self.assertFalse(output.frame_complete)

        output.feed(patch[-1:], 100)
        self.assertEqual(output.rows, {2: "코인"})
        self.assertEqual(output.clears, 1)
        self.assertEqual(observed, [("코인", 100)])
        output.feed(b"\x1b[", 101)
        self.assertFalse(output.frame_complete)
        output.feed(b"H", 102)
        self.assertFalse(output.frame_complete)  # home alone is not the end of a synchronized frame
        output.feed(b"\x1b[?2026l", 102)
        self.assertTrue(output.frame_complete)
        output.feed(b"\x1b[?2026h\x1b[2J\x1b[1;1Hreplacement\x1b[K\x1b[H\x1b[?2026l", 103)
        self.assertTrue(output.frame_complete)
        self.assertEqual(output.count(b"\x1b[?2026h"), 2)
        self.assertEqual(output.count(b"\x1b[?2026l"), 2)
        self.assertEqual(output.rows, {1: "replacement"})
        self.assertEqual(output.clears, 2)

    def test_marker_counts_survive_split_reads_and_tail_eviction(self):
        output = TerminalOutput()
        enter = b"\x1b[?1049h"
        exit_screen = b"\x1b[?1049l"
        disabled = b"External chat is disabled in this build"
        chunks = (enter[:-1], b"h", b" " * 5, enter, b" " * (2 * output.max_tail_bytes),
                  exit_screen[:3], exit_screen[3:] + disabled[:16], disabled[16:])

        for chunk in chunks:
            output.feed(chunk, 0)

        self.assertEqual(len(output.tail), output.max_tail_bytes)
        self.assertNotIn(enter, output.tail)
        self.assertEqual(output.count(enter), 2)
        self.assertEqual(output.count(exit_screen), 1)
        self.assertEqual(output.count(disabled), 1)
        self.assertEqual(output.byte_count, sum(map(len, chunks)))

    def test_oversized_patches_are_discarded_and_next_rows_are_parsed(self):
        output = TerminalOutput()
        output.feed(b"\x1b[1;1H", 0)
        for _ in range(10):
            output.feed(b"x" * (output.max_line_bytes // 2), 0)
            self.assertLessEqual(len(output._line), output.max_line_bytes)
        output.feed(b"\x1b[K", 0)
        self.assertEqual(output.rows, {})

        output.feed(b"\x1b[2;1Htext\x1b[", 0)
        for _ in range(output.max_escape_bytes * 2):
            output.feed(b"0", 0)
            self.assertLessEqual(len(output._escape), output.max_escape_bytes)
        output.feed(b"m\x1b[K", 0)
        self.assertEqual(output.rows, {})

        unexpected_row = f"\x1b[{output.max_rows + 1};1H".encode()
        output.feed(unexpected_row + b"outside viewport\x1b[K\x1b[3;1Hvalid\x1b[K\x1b[H\x1b[?2026l", 0)
        self.assertEqual(output.rows, {3: "valid"})
        self.assertTrue(output.frame_complete)


if __name__ == "__main__":
    unittest.main()
