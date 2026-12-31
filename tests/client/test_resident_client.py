import importlib.util
import json
import os
from pathlib import Path
import socket
import struct
import tempfile
import threading
import unittest
from unittest import mock

source = Path(__file__).resolve().parents[2] / "src/Client/resident_client.py"
spec = importlib.util.spec_from_file_location("resident_client", source)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


def frame(value):
    payload = json.dumps(value).encode()
    return struct.pack(">I", len(payload)) + payload


def receive(peer):
    def exact(n):
        chunks = bytearray()
        while len(chunks) < n:
            part = peer.recv(n - len(chunks))
            if not part:
                raise EOFError
            chunks.extend(part)
        return chunks
    return json.loads(exact(struct.unpack(">I", exact(4))[0]))


@unittest.skipUnless(hasattr(socket, "AF_UNIX") and os.name != "nt", "Unix socket fixture")
class ResidentClientTests(unittest.TestCase):
    def test_start_once_and_verify_before_subscribing(self):
        with tempfile.TemporaryDirectory(dir=os.getcwd()) as root, socket.socket(socket.AF_UNIX) as server:
            client = module.ResidentClient(root)
            starts = []
            def start():
                starts.append(True)
                server.bind(os.path.join(root, "backend.sock"))
                os.chmod(os.path.join(root, "backend.sock"), 0o600)
                server.listen()
            for _ in range(2):
                client.connect(start_daemon=start)
                with server.accept()[0] as peer:
                    self.assertEqual(receive(peer)["op"], "iisaccsonSubscribe")
                client.close()
            self.assertEqual(starts, [True])

    def test_never_launch_for_unsafe_path_or_retry_failed_launch(self):
        with tempfile.TemporaryDirectory(dir=os.getcwd()) as root:
            client = module.ResidentClient(root)
            path = Path(root) / "backend.sock"
            path.symlink_to("missing")
            with self.assertRaises(PermissionError):
                client.connect(start_daemon=lambda: self.fail("untrusted endpoint"))
            path.unlink()
            with self.assertRaisesRegex(RuntimeError, "refused"):
                client.connect(start_daemon=lambda: (_ for _ in ()).throw(RuntimeError("refused")))
            starts = []
            with self.assertRaises(TimeoutError):
                client.connect(start_daemon=lambda: starts.append(True), timeout=0.06)
            self.assertEqual(starts, [True])

    def test_default_start_and_explicit_probe_isolation(self):
        with tempfile.TemporaryDirectory(dir=os.getcwd()) as root, mock.patch.dict(os.environ, {"HOME": root}):
            os.environ.pop("SOCIETY_LOCAL_BROKER_DIR", None)
            with mock.patch.object(module, "_start_installed", side_effect=RuntimeError("start requested")) as start:
                with self.assertRaises(FileNotFoundError):
                    module.ResidentClient().connect(start_daemon=False)
                with self.assertRaises(FileNotFoundError):
                    module.ResidentClient(root).connect()
                start.assert_not_called()
                with self.assertRaisesRegex(RuntimeError, "start requested"):
                    module.ResidentClient().connect()
                os.environ["SOCIETY_LOCAL_BROKER_DIR"] = root
                with self.assertRaises(FileNotFoundError):
                    module.ResidentClient().connect()
                start.assert_called_once_with()

    def test_stream_cancel_and_no_other_client_response(self):
        with tempfile.TemporaryDirectory(dir=os.getcwd()) as root:
            path = os.path.join(root, "backend.sock")
            server = socket.socket(socket.AF_UNIX)
            server.bind(path)
            os.chmod(path, 0o600)
            server.listen()
            errors = []
            def daemon():
                try:
                    with server.accept()[0] as peer:
                        sub = receive(peer)
                        peer.sendall(frame({"type": "result", "id": sub["id"], "accepted": True,
                                            "resident": {"state": "ready"}}))
                        request = receive(peer)
                        peer.sendall(frame({"type": "result", "id": request["id"], "accepted": True}))
                        peer.sendall(frame({"type": "iisaccsonEvent", "id": request["id"],
                                            "event": {"kind": "delta", "text": "answer"}}))
                        cancel = receive(peer)
                        self.assertEqual(cancel["requestId"], request["id"])
                        peer.sendall(frame({"type": "iisaccsonEvent", "id": request["id"],
                                            "event": {"kind": "finished", "finish_reason": "cancelled"}}))
                except Exception as exc:
                    errors.append(exc)
            worker = threading.Thread(target=daemon, daemon=True)
            worker.start()
            try:
                with module.ResidentClient(root) as client:
                    self.assertEqual(client.receive()["resident"]["state"], "ready")
                    ticket = client.generate([{"role": "user", "content": "hello"}])
                    self.assertTrue(client.receive()["accepted"])
                    self.assertEqual(client.receive()["event"]["text"], "answer")
                    client.cancel(ticket)
                    self.assertEqual(client.receive()["event"]["finish_reason"], "cancelled")
                    with self.assertRaises(ValueError):
                        client.cancel(ticket)
            finally:
                worker.join(timeout=5)
                server.close()
            self.assertFalse(worker.is_alive())
            self.assertEqual(errors, [])

    def test_invalid_frame_closes_connection(self):
        with tempfile.TemporaryDirectory(dir=os.getcwd()) as root:
            path = os.path.join(root, "backend.sock")
            server = socket.socket(socket.AF_UNIX)
            server.bind(path)
            os.chmod(path, 0o600)
            server.listen()
            def daemon():
                with server.accept()[0] as peer:
                    receive(peer)
                    peer.sendall(struct.pack(">I", 0xFFFFFFFF))
            worker = threading.Thread(target=daemon, daemon=True)
            worker.start()
            try:
                client = module.ResidentClient(root)
                client.connect()
                with self.assertRaises(ValueError):
                    client.receive()
                with self.assertRaises(ConnectionError):
                    client.receive()
            finally:
                worker.join(timeout=5)
                server.close()
            self.assertFalse(worker.is_alive())


if __name__ == "__main__":
    unittest.main()
