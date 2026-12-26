"""scripts/ci/cs2-buildid.py: reading CS2's public buildid out of Steam's answers (no network)."""
import gzip
import importlib.util
import struct
import unittest
from pathlib import Path
from unittest import mock

SCRIPT = Path(__file__).resolve().parent.parent / "scripts" / "ci" / "cs2-buildid.py"
spec = importlib.util.spec_from_file_location("cs2_buildid", SCRIPT)
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

VDF = '''"appinfo"
{
	"appid"		"730"
	"common" { "name" "A \\"quoted\\" { name" }
	"depots"
	{
		"2347773" { "manifests" { "public" { "gid" "1437290436937770657" } } }
		"branches"
		{
			"1.40.8.8" { "buildid" "19251152" }
			"public" { "buildid" "27459479" "timeupdated" "1797473707" }
			"beta" { "buildid" "99999999" }
		}
	}
}
'''


def info_message(text=VDF, app=730, pending=0):
    entry = m.field_int(1, app) + (m.field_bytes(5, text.encode() + b"\0") if text else b"")
    return m.pack_message(m.PRODUCT_INFO_RESPONSE, m.field_bytes(1, entry) + m.field_int(6, pending))


def bundle(*messages, zipped=True):
    inner = b"".join(struct.pack("<I", len(x)) + x for x in messages)
    return m.pack_message(m.MULTI, m.field_int(1, len(inner) if zipped else 0) +
                          m.field_bytes(2, gzip.compress(inner) if zipped else inner))


def logon(result=1):
    return m.pack_message(m.LOGON_RESPONSE, m.field_int(1, result), steamid=m.ANONYMOUS_USER | 7, session=42)


class FakeSocket:
    def __init__(self, *packets):
        self.packets, self.sent, self.closed = list(packets), [], False

    def send(self, data):
        self.sent.append(data)

    def recv(self):
        if not self.packets:
            raise OSError("timed out")
        return self.packets.pop(0)

    def close(self):
        self.closed = True


def ask(*packets):
    ws = FakeSocket(*packets)
    with mock.patch.object(m, "WebSocket", return_value=ws):
        try:
            return m.app_info("cm:443"), ws
        finally:
            assert ws.closed


class BuildIdTest(unittest.TestCase):
    def test_public_branch_only(self):
        self.assertEqual(m.public_buildid(VDF), "27459479")

    def test_bad_buildid_is_refused(self):
        with self.assertRaises(ValueError):
            m.public_buildid(VDF.replace("27459479", "x; rm"))
        with self.assertRaises(KeyError):
            m.public_buildid('"appinfo" { "depots" { } }')

    def test_varint_round_trip(self):
        for n in (0, 1, 127, 128, 65580, m.ANONYMOUS_USER):
            self.assertEqual(m.read_varint(m.varint(n), 0)[0], n)

    def test_answer_in_a_zipped_bundle(self):
        text, ws = ask(bundle(logon()), bundle(m.pack_message(5000, b""), info_message()))
        self.assertEqual(m.public_buildid(text), "27459479")
        (_, header, body), = m.unpack_messages(ws.sent[-1])
        self.assertEqual((header[1], header[2]), ([m.ANONYMOUS_USER | 7], [42]))
        self.assertEqual(m.parse(m.parse(body)[2][0])[1], [730])

    def test_plain_bundle_and_pending_answers(self):
        text, _ = ask(logon(), bundle(info_message(text="", pending=1), zipped=False), info_message())
        self.assertEqual(m.public_buildid(text), "27459479")

    def test_refused_logon_and_empty_answer(self):
        for packets in ((logon(result=5),), (logon(), info_message(text="")), (logon(),)):
            with self.assertRaises(OSError):
                ask(*packets)

    def test_next_server_after_a_failure(self):
        with mock.patch.object(m, "servers", return_value=["a:1", "b:2"]), \
                mock.patch.object(m, "app_info", side_effect=[OSError("down"), VDF]), \
                mock.patch("builtins.print") as out:
            m.main()
        self.assertEqual(out.call_args_list[-1].args, ("27459479",))

    def test_tries_are_spread_over_data_centers(self):
        found = [{"endpoint": "a%d:1" % i, "dc": "a"} for i in range(6)]
        found += [{"endpoint": "b0:1", "dc": "b"}, {"endpoint": "c0:1", "dc": "c"}]
        self.assertEqual(m.pick(found), ["a0:1", "b0:1", "c0:1", "a1:1", "a2:1"])
        self.assertEqual(m.pick([{"endpoint": "x:1"}, {"endpoint": "y:1"}]), ["x:1", "y:1"])

    def test_no_answer_is_an_error(self):
        with mock.patch.object(m, "servers", return_value=["a:1"]), \
                mock.patch.object(m, "app_info", side_effect=OSError("down")), mock.patch("builtins.print"):
            with self.assertRaises(SystemExit) as end:
                m.main()
        self.assertTrue(end.exception.code)


if __name__ == "__main__":
    unittest.main()
