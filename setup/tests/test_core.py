"""The core: error codes, the run's log (safe to share), the step runner."""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from portsetup import core  # noqa: E402


class Fails(core.Step):
    name = 'A failing step'

    def run(self, cfg, log, progress, cancelled):
        log('working in ' + cfg.root + ' and ' + os.path.expanduser('~'))
        raise core.StepError('D101')


class Crashes(core.Step):
    name = 'A crashing step'

    def run(self, cfg, log, progress, cancelled):
        raise ValueError('boom')


class Core(unittest.TestCase):
    def run_one(self, step):
        with tempfile.TemporaryDirectory() as tmp:
            cfg = core.Config(root=os.path.join(tmp, 'Setup'), source=tmp)
            seen, end = [], []
            th, _ = core.run_steps(cfg, [step], seen.append, lambda *a: None, lambda ok, m: end.append((ok, m)))
            th.join()
            text = open(core.latest_log(cfg.root)).read()
            return end[0], text, cfg.root

    def test_codes_well_formed(self):
        for code, (title, todo) in core.ERRORS.items():
            self.assertRegex(code, r'^[SDTNBL]\d{3}$')
            self.assertTrue(title and todo)

    def test_error_code_in_result_and_log(self):
        (ok, msg), text, root = self.run_one(Fails())
        self.assertFalse(ok)
        self.assertTrue(msg.startswith('Error D101: The required disc is missing.'))
        self.assertIn('Error D101', text)
        self.assertIn('Result: Error D101', text)

    def test_log_hides_folders(self):
        (_, _), text, root = self.run_one(Fails())
        self.assertNotIn(root, text)
        self.assertNotIn(os.path.expanduser('~') + os.sep, text)
        self.assertIn('<setup folder>', text)

    def test_header_has_system_facts(self):
        (_, _), text, _ = self.run_one(Fails())
        self.assertIn('System: ', text)
        self.assertIn('Steps: A failing step', text)

    def test_unexpected_is_s001_with_traceback(self):
        (ok, msg), text, _ = self.run_one(Crashes())
        self.assertTrue(msg.startswith('Error S001'))
        self.assertIn('ValueError: boom', text)

    def test_old_style_error_is_s001(self):
        self.assertEqual(core.StepError('some text').code, 'S001')
        self.assertEqual(core.StepError('N301', 'x').code, 'N301')


if __name__ == '__main__':
    unittest.main()
