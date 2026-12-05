import csv
from pathlib import Path
import tempfile
import unittest

import report


class CaptureIntegrity(unittest.TestCase):
    def rows(self, name):
        with (report.HERE/"history"/name).open(newline="") as src:
            return list(csv.DictReader(src))

    def test_stencil_only_difference(self):
        rows=self.rows("packed-2.csv")
        rows[-1]["A_B_ds"]="0/1"
        with self.assertRaisesRegex(ValueError,"depth/stencil mismatch"):
            report.compare(rows,"packed",65)

    def test_truncated_and_reordered_live(self):
        rows=self.rows("live-1.csv")
        with self.assertRaisesRegex(ValueError,"100 samples"):
            report.compare(rows[:-1],"packed-live",100)
        rows[8],rows[9]=rows[9],rows[8]
        with self.assertRaisesRegex(ValueError,"unordered"):
            report.compare(rows,"packed-live",100)

    def test_disabled_candidate(self):
        rows=self.rows("packed-1.csv")
        rows[0]["applied"]="0"
        with self.assertRaisesRegex(ValueError,"batching coverage"):
            report.compare(rows,"packed",49)

    def test_native_stencil_byte(self):
        with tempfile.TemporaryDirectory() as d:
            d=Path(d)
            data=bytearray(4*report.PIXELS)
            for name in ("live","reference","candidate"):
                (d/(name+".d24s8")).write_bytes(data)
            data[-1]=1
            (d/"candidate.d24s8").write_bytes(data)
            with self.assertRaisesRegex(ValueError,"native oracle files differ"):
                report.oracle(d)

if __name__=="__main__":
    unittest.main()
