# SPDX-License-Identifier: AGPL-3.0-or-later
"""make runs the tests side by side, from a list. So: is each of them in it?"""
import re
import subprocess
import unittest
from pathlib import Path

HERE = Path(__file__).parent


def names(suite):
    for test in suite:
        if isinstance(test, unittest.TestSuite):
            yield from names(test)
        else:
            yield test.id().removeprefix("tests.")


class All(unittest.TestCase):
    def test_every_test_is_in_the_list(self):
        rules = subprocess.run(["make", "-pnq", "test"], cwd=HERE.parent, capture_output=True, text=True).stdout
        listed = [name.removeprefix("run-") for name in re.search(r"^test: (.*)$", rules, re.M)[1].split()]
        every = set(names(unittest.defaultTestLoader.discover(HERE, top_level_dir=HERE.parent)))
        self.assertGreater(len(every), 100)
        self.assertEqual([test for test in sorted(every) if not any((test + ".").startswith(name + ".") for name in listed)], [])


if __name__ == "__main__":
    unittest.main()
