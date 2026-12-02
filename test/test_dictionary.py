"""Run with Python from a Visual Studio developer shell. Uses a temporary dictionary."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from pathlib import Path
import os
import msvcrt
import subprocess
from threading import Timer
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]


class DictionaryRegression(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build = tempfile.TemporaryDirectory()
        cls.addClassCleanup(build.cleanup)
        cls.exe = Path(build.name) / "dictionary_driver.exe"
        units = ["pinyin_file_io", "pinyin_data", "candidate_item", "util", "settings",
                 "pinyin_virtual_cursor", "pinyin_split", "pinyin_composition", "word_matcher",
                 "pinyin_matcher", "win/proto_engine", "win/dictionary_client", "win/dictionary_pipe"]
        subprocess.run(["cl", "/nologo", "/EHsc", "/std:c++17", "/utf-8", "/O2",
                        "/D_CRT_SECURE_NO_WARNINGS", "/I" + str(ROOT / "src"),
                        str(ROOT / "test" / "dictionary_driver.cpp"),
                        *(str(ROOT / "src" / (u + ".cpp")) for u in units),
                        "/Fe:" + str(cls.exe), "/link", "user32.lib"], cwd=build.name, check=True)

        cls.server = Path(build.name) / "ClassicABCDict.exe"
        subprocess.run(["cl", "/nologo", "/EHsc", "/std:c++17", "/utf-8", "/O2",
                        str(ROOT / "src/win/dictionary_server.cpp"),
                        *(u.rsplit("/", 1)[-1] + ".obj" for u in units if u not in {"win/proto_engine", "win/dictionary_client"}),
                        "/Fe:" + str(cls.server), "/link", "user32.lib"], cwd=build.name, check=True)

    def setUp(self):
        self.stack = ExitStack()
        self.addCleanup(self.stack.close)
        self.work = Path(self.stack.enter_context(tempfile.TemporaryDirectory()))
        self.data = self.work / "data"
        self.data.mkdir()
        self.env = dict(os.environ, LOCALAPPDATA=str(self.work / "local"))
        for name, rows in {"pinyin_map": "a A\nb B\n", "char_freq": "a A 0 1\nb B 0 1\n",
                           "user_dict": "a,a AA 0 1\nb,b BB 0 1\n"}.items():
            (self.data / (name + ".txt")).write_text(rows, encoding="utf-8")

    def client(self, background=False, executable=None):
        args = [executable or self.exe]
        if background:
            args.append("--background")
        p = self.stack.enter_context(subprocess.Popen(
            args, cwd=self.work, env=self.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True))
        self.stack.callback(p.kill)
        self.assertEqual(p.stdout.readline().strip(), "ready")
        return p

    def send(self, p, cmd):
        p.stdin.write(cmd + "\n")
        p.stdin.flush()
        if cmd == "close":
            self.assertEqual(p.wait(timeout=10), 0)
        else:
            self.assertEqual(p.stdout.readline().strip(), "ok")

    def counts(self, name="user_dict"):
        base = self.data / (name + ".txt")
        rows = {tuple(row.split()[:2]): row for row in base.read_text(encoding="utf-8").splitlines()}
        override = self.learned_dir() / base.name
        if override.exists():
            for row in override.read_text(encoding="utf-8").splitlines():
                fields = row.split()
                key = tuple(fields[:2])
                if len(fields) == 2:
                    rows.pop(key, None)
                else:
                    rows[key] = row
        return [(key[1], int(rows[key].split()[-1])) for key in sorted(rows)]

    def learned_dir(self):
        return next((self.work / "local/ClassicABC/learning").iterdir())

    def test_merge_stale_clients(self):
        a, b = self.client(), self.client()
        self.send(a, "word 1")
        self.send(a, "flush")
        self.send(b, "word 2")
        self.send(b, "flush")
        self.assertEqual(self.counts(), [("AA", 2), ("BB", 2)])
        for client in (a, b):
            for cmd in ("word 1", "char 2", "insert"):
                self.send(client, cmd)
        with ThreadPoolExecutor(2) as pool:
            list(pool.map(lambda p: self.send(p, "flush"), (a, b)))
        self.assertEqual(self.counts(), [("AA", 4), ("BB", 2), ("CC", 2)])
        self.assertEqual(self.counts("char_freq"), [("A", 1), ("B", 3)])
        self.send(a, "delete 1")
        self.send(a, "close")
        self.send(b, "word 2")
        self.send(b, "close")
        self.assertEqual(self.counts(), [("BB", 3), ("CC", 2)])

    def test_background_hosts_handoff_while_save_is_blocked(self):
        a, b = self.client(background=True), self.client(background=True)
        self.assertFalse((self.work / "local/ClassicABC/learning").exists())
        self.send(a, "focus")
        self.send(a, "loaded")
        self.send(b, "empty")
        with (self.learned_dir() / "user_dict.txt.lock").open("a+b") as lock:
            lock.seek(0)
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
            try:
                self.send(a, "word 1")
                self.send(a, "startsave")
                self.send(a, "blur")
                self.send(b, "focus")
                self.send(b, "loaded")
                self.send(a, "empty")
            finally:
                lock.seek(0)
                msvcrt.locking(lock.fileno(), msvcrt.LK_UNLCK, 1)
        self.send(a, "flush")
        self.send(b, "word 1")
        self.send(b, "blur")
        self.send(b, "flush")
        self.send(b, "empty")
        self.send(a, "focus")
        self.send(a, "loaded")
        self.assertEqual(self.counts(), [("AA", 3), ("BB", 1)])
        self.send(a, "close")
        self.send(b, "close")

    def test_shared_service_focus_learning_and_fallback(self):
        (self.data / "pinyin_map.txt").write_text("a ABCDEFGHIJKL\nb B\n", encoding="utf-8")
        server = self.start_service()
        duplicate = subprocess.run([self.server, self.data], cwd=self.work,
                                   input="", text=True, capture_output=True, timeout=5)
        self.assertEqual(duplicate.returncode, 2)
        a = self.client(background=True)
        b = self.client(background=True, executable=os.environ.get("CLASSICABC_TEST_SECOND_CLIENT"))
        for cmd in ("focus", "type A", "next", "pick 0 K", "empty", "blur", "drain"):
            self.send(a, cmd)
        for cmd in ("focus", "type A", "pick 0 K", "type AA", "erase 0 AA", "empty"):
            self.send(b, cmd)
        for cmd in ("type AB", "choose A", "choose B", "drain", "type AB", "choose AB", "empty", "type A"):
            self.send(b, cmd)
        self.send(b, "drain")
        server.communicate("\n", timeout=10)
        self.assertEqual(server.returncode, 0)
        self.assertNotIn("AA", dict(self.counts()))
        self.assertEqual(dict(self.counts())["AB"], 2)
        self.assertEqual(dict(self.counts("char_freq"))["K"], 2)
        for cmd in ("refresh", "loaded", "refresh", "choose K", "close"):
            self.send(b, cmd)
        self.send(a, "close")

    def start_service(self):
        server = self.stack.enter_context(subprocess.Popen(
            [self.server, self.data], cwd=self.work, env=self.env, stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, text=True))
        self.stack.callback(server.kill)
        self.assertIn("Ready", server.stdout.readline())
        return server

    def test_contended_service_keeps_clients_light(self):
        server = self.start_service()
        clients = [self.client(background=True) for _ in range(16)]
        def enter(p):
            for cmd in ("focus", "type A", "empty"):
                self.send(p, cmd)
        with ThreadPoolExecutor(len(clients)) as pool:
            list(pool.map(enter, clients))
        for p in clients:
            self.send(p, "awaitCandidates")
            self.send(p, "choose A")
            self.send(p, "empty")
            self.send(p, "blur")
            self.send(p, "drain")
        server.communicate("\n", timeout=10)
        self.assertEqual(dict(self.counts("char_freq"))["A"], 17)

    def test_commit_while_service_is_suspended(self):
        try:
            import psutil
        except ImportError:
            self.skipTest("service suspension test requires psutil")
        server = self.start_service()
        client = self.client(background=True)
        for cmd in ("focus", "type A"):
            self.send(client, cmd)
        process = psutil.Process(server.pid)
        process.suspend()
        try:
            start = time.perf_counter()
            self.send(client, "space A")
            elapsed = time.perf_counter() - start
        finally:
            process.resume()
        self.assertLess(elapsed, 0.14)
        self.send(client, "drain")
        server.communicate("\n", timeout=10)
        self.assertEqual(dict(self.counts("char_freq"))["A"], 2)

    def test_slow_learning_queue_has_total_wait_budget(self):
        try:
            import psutil
        except ImportError:
            self.skipTest("service suspension test requires psutil")
        server = self.start_service()
        client = self.client(background=True)
        self.send(client, "focus")
        process = psutil.Process(server.pid)
        process.suspend()
        watchdog = Timer(2, process.resume)
        watchdog.start()
        try:
            self.send(client, "queueEdits")
            start = time.perf_counter()
            self.send(client, "expectDrainTimeout")
            self.assertLess(time.perf_counter() - start, 0.8)
        finally:
            watchdog.cancel()
            watchdog.join()
            process.resume()
        self.send(client, "drain")
        self.send(client, "close")
        server.communicate("\n", timeout=10)

    def test_failed_write_then_retry_and_delete_last_row(self):
        a = self.client()
        blocker = self.learned_dir() / "user_dict.txt.merge.tmp"
        blocker.mkdir()
        self.send(a, "word 1")
        self.send(a, "char 2")
        self.send(a, "flush")
        self.assertEqual(self.counts(), [("AA", 1), ("BB", 1)])
        blocker.rmdir()
        self.send(a, "flush")
        self.assertEqual(self.counts(), [("AA", 2), ("BB", 1)])
        self.assertEqual(self.counts("char_freq"), [("A", 1), ("B", 2)])
        self.send(a, "delete 1")
        self.send(a, "delete 1")
        self.send(a, "close")
        self.assertEqual(self.counts(), [])

    def test_focus_changes_and_shutdown(self):
        p = self.client()
        self.send(p, "stress")
        start = time.perf_counter()
        self.send(p, "close")
        elapsed = time.perf_counter() - start
        print(f"Shutdown with a two-word dictionary: {elapsed * 1000:.1f} ms")
        self.assertLess(elapsed, 2)

    def test_streaming_insert_delete_and_prefix_keys(self):
        path = self.data / "user_dict.txt"
        path.write_text("c,c C 0 1\nc,c CCA 0 7\nd,d DD 0 2", encoding="utf-8")
        client = self.client()
        self.send(client, "insert")
        self.send(client, "delete 2")
        self.send(client, "insert")
        self.send(client, "word 2")
        self.send(client, "close")
        self.assertEqual(self.counts(), [("C", 1), ("CC", 2), ("CCA", 7), ("DD", 2)])

    def test_out_of_order_dictionary_across_sort_batches(self):
        path = self.data / "user_dict.txt"
        rows = [f"b,b B{i:06} 0 1" for i in range(50000)]
        path.write_text("\n".join(reversed(rows)), encoding="utf-8")
        existing = path.with_suffix(".txt.merge.tmp.sort-0")
        existing.write_bytes(b"existing")
        client = self.client()
        self.send(client, "word 1")
        self.send(client, "insert")
        self.send(client, "close")
        written = path.read_text(encoding="utf-8").splitlines()
        self.assertEqual(written, list(reversed(rows)))
        learned = (self.learned_dir() / path.name).read_text(encoding="utf-8").splitlines()
        self.assertEqual(len(learned), 2)
        self.assertEqual(learned[0].split()[-1], "2")
        self.assertEqual(learned[1], "c,c CC 1 1")
        self.assertEqual(list(self.data.glob("*.merge.tmp*")), [existing])
        self.assertEqual(existing.read_bytes(), b"existing")


if __name__ == "__main__":
    unittest.main()
