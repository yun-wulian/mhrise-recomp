import tempfile
import unittest
from pathlib import Path

import run


class Verification(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.output = Path(temp.name)

    def paired(self):
        lines = []
        for i, order in enumerate(('AB', 'BA'), 1):
            lines += [
                f'DEPTH_AB_TAPE frame={i} ordinal=0 sample={i} recorded=1 applied=2',
                f'DEPTH_AB frame={i} pass=0 order={order} equal=1 first_bad=-1 pixels=921600 '
                'live_changed_ds=1/1 original_A_ds=0/0 original_B_ds=0/0 A_B_ds=0/0 '
                'A_gpu_us=145 B_gpu_us=120 A_cpu_us=200 B_cpu_us=240',
            ]
        (self.output/'game.log').write_text('\n'.join(lines))
        for name in run.ORACLES:
            (self.output/name).write_bytes(b'\x01\x02\x03\x04' * 921600)

    def test_native_oracles_and_all_pairs(self):
        self.paired()
        self.assertEqual(run.validate('packed', self.output, 2, 0, 0)['oracle_bytes'], 3686400)
        path = self.output/'game.log'
        path.write_text(path.read_text().replace('original_B_ds=0/0', 'original_B_ds=0/1', 1))
        with self.assertRaisesRegex(ValueError, 'D24/S8 mismatch'):
            run.validate('packed', self.output, 2, 0, 0)

    def test_incomplete_or_stale_oracle_rejected(self):
        self.paired()
        with (self.output/run.ORACLES[2]).open('r+b') as target:
            target.write(b'\xff')
        with self.assertRaisesRegex(ValueError, 'bytes differ'):
            run.validate('packed', self.output, 2, 0, 0)
        (self.output/run.ORACLES[2]).unlink()
        with self.assertRaises(FileNotFoundError):
            run.validate('packed', self.output, 2, 0, 0)

    def test_live_abba_and_fallback(self):
        lines = []
        for i, arm in enumerate('ABBAABBA'):
            lines.append(f'LIVE_AB seq={i+1} block={i//4} step={i%4} frame={i+200} arm={arm} '
                         f'warmup={int(i<4)} valid=1 fallback=none draws=9 tape_draws=9 applied=1 thread_us=17 gpu_us=9')
        path = self.output/'game.log'
        def check(log):
            path.write_text('\n'.join(log))
            return run.validate('packed-live', self.output, 8, 4, 0)
        self.assertEqual(check(lines)['measured_abba_blocks'], 1)
        with self.assertRaisesRegex(ValueError, 'Incomplete|Expected complete'):
            check(lines[:-1])
        with self.assertRaisesRegex(ValueError, 'Broken ABBA'):
            check(lines[:5]+[lines[6],lines[5]]+lines[7:])
        with self.assertRaisesRegex(ValueError, 'Invalid live'):
            check([line.replace('fallback=none', 'fallback=flushed') for line in lines])

    def test_runs_have_independent_evidence_directories(self):
        args = run.parser().parse_args(['run','--mode','packed','--apk','a.apk','--runner','runner',
            '--driver','system','--save','save','--output',str(self.output)])
        first = run.Run(args)
        marker = first.output/'candidate.d24s8'
        marker.write_bytes(b'previous backup')
        second = run.Run(args)
        self.assertNotEqual(first.remote, second.remote)
        self.assertFalse((second.output/marker.name).exists())
        self.assertEqual(marker.read_bytes(), b'previous backup')

    def test_unpaired_tail_is_still_pixel_checked(self):
        self.paired()
        path = self.output/'game.log'
        records = path.read_text().splitlines()
        tail = [line.replace('frame=1','frame=3').replace('sample=1','sample=3') for line in records[:2]]
        path.write_text('\n'.join(records+tail))
        result = run.validate('packed', self.output, 3, 0, 0)
        self.assertEqual((result['abba_blocks'],result['unpaired_tail_frames']), (1,1))
        path.write_text('\n'.join(records+[line.replace('equal=1','equal=0') for line in tail]))
        with self.assertRaisesRegex(ValueError, 'D24/S8 mismatch'):
            run.validate('packed', self.output, 3, 0, 0)


if __name__ == '__main__':
    unittest.main()
