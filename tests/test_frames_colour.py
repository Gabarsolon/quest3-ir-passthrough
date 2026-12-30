"""Colour from several frames: the trained filters fit the shader, and leave plain brightness alone."""
from pathlib import Path
import re
import unittest

SOURCE = (Path(__file__).resolve().parents[1] / 'tools/colour_decode.js').read_text(encoding='utf-8')


class FramesColourTests(unittest.TestCase):
    def test_filters(self):
        numbers = [int(n) for n in re.search(r'const MF_TAPS = \[(.*?)\];', SOURCE, re.S)[1].split(',')]
        # 4 places in a cell x 4 textureGathers x 4 outputs x 4 weights.
        self.assertEqual(len(numbers), 256)
        self.assertIn('uniform vec4 taps[64];', SOURCE)
        for place in range(4):
            for output in range(4):
                total = sum(numbers[64 * place + 16 * gather + 4 * output + k] for gather in range(4) for k in range(4))
                self.assertLess(abs(total), 100, 'an even picture must not get a colour')


if __name__ == '__main__':
    unittest.main()
