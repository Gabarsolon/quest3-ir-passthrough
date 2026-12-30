"""The draw hooks must not keep their data in Frida's per-listener slots."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


class HookDataTests(unittest.TestCase):
    def test_hooks_use_their_own_memory(self):
        # Frida 17 has two slots per function and does not check; we attach up to three.
        for name in ('colour_decode.c', 'system_passthrough.c'):
            source = (ROOT / 'tools' / name).read_text(encoding='utf-8')
            hooks = source[source.index('void on_enter('):]
            self.assertNotIn('GUM_IC_GET_INVOCATION_DATA', hooks, name)
            # Another context's draw must return before it touches this context's call.
            self.assertLess(hooks.index('eglGetCurrentContext() != render_context) return;'),
                            hooks.index('&control.call'), name)


if __name__ == '__main__':
    unittest.main()
