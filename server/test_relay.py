"""End-to-end UDP integration test for server/crash_relay.cpp."""
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

MAGIC = b"CMR1"
MSG_CREATE, MSG_CREATED, MSG_JOIN, MSG_JOINED, MSG_JOIN_ERR = 1, 2, 3, 4, 5
MSG_PEER_JOIN, MSG_KEEPALIVE, MSG_KEEPALIVE_ACK, MSG_FWD, MSG_CLOSE = 6, 7, 8, 9, 10


def main():
    exe = Path(sys.argv[1])
    port = 47899
    proc = subprocess.Popen(
        [str(exe), "--bind", "127.0.0.1", "--port", str(port)],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    try:
        line = proc.stdout.readline()
        assert "listening on UDP 127.0.0.1:47899" in line, f"Unexpected startup line: {line!r}"
        srv = ("127.0.0.1", port)

        host = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        client = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        host.settimeout(2.0)
        client.settimeout(2.0)
        host.bind(("127.0.0.1", 0))
        client.bind(("127.0.0.1", 0))

        # 1. Host CREATE
        host_tok = 0x11223344
        pkt = MAGIC + struct.pack(">BIIH6s", MSG_CREATE, host_tok, 0xC0A8010A, 47810, b"\x00" * 6)
        host.sendto(pkt, srv)
        data, _ = host.recvfrom(256)
        assert len(data) == 21 and data[:4] == MAGIC and data[4] == MSG_CREATED
        tok_out, code, ext_ip, ext_port = struct.unpack(">I6sIH", data[5:])
        assert tok_out == host_tok
        assert ext_ip == 0x7F000001 and ext_port == host.getsockname()[1]
        print(f"OK CREATE -> code {code.decode()}")

        # 2. Client JOIN
        client_tok = 0x55667788
        pkt = MAGIC + struct.pack(">BI6sIH", MSG_JOIN, client_tok, code, 0xC0A80214, 50000)
        client.sendto(pkt, srv)
        data, _ = client.recvfrom(256)
        assert len(data) == 23 and data[4] == MSG_JOINED
        ctok, peer_id, h_ext_ip, h_ext_port, h_loc_ip, h_loc_port = struct.unpack(">IHIHIH", data[5:])
        assert ctok == client_tok and peer_id == 1
        assert h_ext_ip == 0x7F000001 and h_ext_port == host.getsockname()[1]
        assert h_loc_ip == 0xC0A8010A and h_loc_port == 47810

        data, _ = host.recvfrom(256)
        assert len(data) == 23 and data[4] == MSG_PEER_JOIN
        htok, p_id, c_ext_ip, c_ext_port, c_loc_ip, c_loc_port = struct.unpack(">IHIHIH", data[5:])
        assert htok == host_tok and p_id == 1 and c_ext_port == client.getsockname()[1]
        print("OK JOIN + PEER_JOIN")

        # 3. Client -> Host FWD
        payload = b"CML1hello-client"
        client.sendto(MAGIC + struct.pack(">BIH", MSG_FWD, client_tok, 0) + payload, srv)
        data, _ = host.recvfrom(256)
        assert data[:4] == MAGIC and data[4] == MSG_FWD
        src_id = struct.unpack(">H", data[5:7])[0]
        assert src_id == 1 and data[7:] == payload

        # 4. Host -> Client FWD
        reply = b"CML1welcome-host"
        host.sendto(MAGIC + struct.pack(">BIH", MSG_FWD, host_tok, 1) + reply, srv)
        data, _ = client.recvfrom(256)
        assert data[:4] == MAGIC and data[4] == MSG_FWD
        src_id = struct.unpack(">H", data[5:7])[0]
        assert src_id == 0 and data[7:] == reply
        print("OK bidirectional FWD")

        # 5. KEEPALIVE
        host.sendto(MAGIC + struct.pack(">BI6s", MSG_KEEPALIVE, host_tok, code), srv)
        data, _ = host.recvfrom(256)
        assert len(data) == 9 and data[4] == MSG_KEEPALIVE_ACK
        print("OK KEEPALIVE")

        # 6. Unknown code -> JOIN_ERR
        client.sendto(MAGIC + struct.pack(">BI6sIH", MSG_JOIN, 0x9999, b"ZZZ999", 0, 0), srv)
        data, _ = client.recvfrom(256)
        assert len(data) == 10 and data[4] == MSG_JOIN_ERR and data[9] == 1
        print("OK JOIN_ERR for unknown room")

        # 7. CLOSE room -> subsequent JOIN returns NOT_FOUND
        host.sendto(MAGIC + struct.pack(">BI6s", MSG_CLOSE, host_tok, code), srv)
        time.sleep(0.05)
        client.sendto(MAGIC + struct.pack(">BI6sIH", MSG_JOIN, 0xAAAA, code, 0, 0), srv)
        data, _ = client.recvfrom(256)
        assert len(data) == 10 and data[4] == MSG_JOIN_ERR and data[9] == 1
        print("OK CLOSE removes room")

        print("ALL RELAY SERVER TESTS PASSED!")
    finally:
        proc.terminate()
        proc.wait(timeout=3)


if __name__ == "__main__":
    main()
