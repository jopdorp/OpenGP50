"""tools/gp50_session.py without a pedal: one owner at a time, a failed flash stops the session, end stays honest."""
import os
import shutil
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import gp50_session as session


class Session(unittest.TestCase):
    def test_second_owner_refused_and_failed_flash_stops_the_session(self):
        rig = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, rig)
        (rig / "hw-log.md").write_text("")
        (rig / "x.bin").write_bytes(b"x")
        with patch.multiple(session, RIG=rig, LOCK=rig / "lock", OWNER=rig / "lock.owner"), \
                patch.object(session, "scan", return_value=[("app", None)]):
            token = session.begin("first")
            with self.assertRaisesRegex(SystemExit, "owned by first"):
                session.begin("second")
            with patch.dict(os.environ, GP50_SESSION=token):
                self.assertEqual(session.hardware(lambda: 1, rig / "x.bin"), 1)
                with self.assertRaisesRegex(SystemExit, "only gp50_session.py recover"):
                    session.hardware(lambda: self.fail("ran after a failed flash"))
                self.assertEqual(session.end(), 1)
            self.assertTrue((rig / "hw-log.md").read_text().splitlines()[-1].startswith("pedal NOT OK, held"))
            with self.assertRaisesRegex(SystemExit, "stale"):
                session.begin("third")


if __name__ == "__main__":
    unittest.main()
