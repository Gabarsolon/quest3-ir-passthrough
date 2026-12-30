"""The IR compositor script must stop its reader thread before freeing what that thread uses."""
from pathlib import Path
import shutil
import subprocess
import unittest

from test_system_contexts import function

ROOT = Path(__file__).resolve().parents[1]


class CleanupTests(unittest.TestCase):
    def test_reader_thread_stops_before_the_pose_tracker_is_freed(self):
        source = (ROOT / 'tools/system_passthrough.js').read_text(encoding='utf-8')
        script = r'''
const assert = require('node:assert/strict');
const order = [], nothing = {isNull: () => true};
let disposed = false, poseTracker = {isNull: () => false};
let framebuffer = 0, program = 0, antialiasProgram = 0, prepassFramebuffer = 0, prepassProgram = 0;
const sources = [], context = {toString: () => 'context'}, ptr = () => nothing, send = () => {};
const api = {stopIngest: () => order.push('reader stopped')};
const destroyPoseTracker = () => order.push('tracker freed');
FUNCTION
cleanup(false);
cleanup(false);
assert.deepEqual(order, ['reader stopped', 'tracker freed']);
'''.replace('FUNCTION', function(source, 'function cleanup('))
        node = shutil.which('node')
        if not node:
            self.skipTest('node is not installed')
        result = subprocess.run([node, '-e', script], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == '__main__':
    unittest.main()
