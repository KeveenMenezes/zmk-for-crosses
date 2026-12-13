#!/usr/bin/env python3
"""Host agent for the Crosses clipboard bridge (docs/clipboard.md).

Talks to the keyboard over Raw HID (usage page 0xFF60, usage 0x61):

  daemon           answers &clip_pull with the clipboard (pbpaste) or with a file queued by
                   send-file, and receives &clip_send relays (text -> pbcopy, file -> ~/Downloads)
  send-file PATH   queues PATH for the next &clip_pull (answered by the running daemon)
  list             lists the keyboards found

daemon and list only take Raw HID devices whose product name contains --product (default "Crosses",
the keyboard is "Crosses 36"): another QMK/VIA/ZMK board uses the same usage page.

Requires the hidapi Python package (pip install -r requirements.txt). Both the "hidapi"
(cython-hidapi) and the "hid" (pyhidapi) packages import as `hid`; either works.
"""

import argparse
import os
import random
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

try:
    import hid
except ImportError:
    sys.exit("clip-agent: missing the hidapi package (pip install -r requirements.txt)")

USAGE_PAGE = 0xFF60
USAGE = 0x61
PRODUCT = "Crosses"  # CONFIG_ZMK_KEYBOARD_NAME is "Crosses 36"
PROTOCOL_VERSION = 2
MIN_MSG_SIZE = 32  # report size: the keyboard says it in PULL_REQUEST [6], and it is the length of each report
MAX_MSG_SIZE = 64
NAME_MAX = 23
LIMIT = 32 * 1024  # CONFIG_ZMK_CLIP_BUFFER_SIZE; the keyboard also sends its own limit
WINDOW_S = 10.0  # CONFIG_ZMK_CLIP_PULL_WINDOW_MS

# keyboard -> host
KB_PULL_REQUEST = 0xC1
KB_ACK = 0xC2
KB_NACK = 0xC3
KB_SEND_BEGIN = 0xC4
KB_SEND_CHUNK = 0xC5
KB_SEND_END = 0xC6
# host -> keyboard
HOST_BEGIN = 0xD1
HOST_CHUNK = 0xD2
HOST_END = 0xD3
HOST_SEND_ACK = 0xD4
HOST_SEND_NACK = 0xD5
HOST_SEND_WINDOW = 0xD6

KIND_TEXT = 0
KIND_FILE = 1

NACK_REASONS = {
    1: "tempo esgotado",
    2: "maior que o buffer do teclado",
    3: "bloco fora de ordem",
    4: "tamanho errado",
    5: "CRC não confere",
    6: "vazio",
    7: "mensagem inválida",
}

STATE_DIR = Path.home() / ".clip-agent"
QUEUED_FILE = STATE_DIR / "queued-file"
DOWNLOADS = Path.home() / "Downloads"
UTF8_ENV = dict(os.environ, LANG="en_US.UTF-8", LC_CTYPE="UTF-8")


def log(msg):
    print(time.strftime("%H:%M:%S"), msg, flush=True)


def notify(msg):
    """macOS notification; best effort."""
    script = 'display notification "%s" with title "clip-agent"' % msg.replace('"', "'")
    subprocess.run(["osascript", "-e", script], capture_output=True, check=False)


class Device:
    """Same calls over the two Python bindings of hidapi.

    `size` is the keyboard's Raw HID report size (CONFIG_RAW_HID_REPORT_SIZE), learned from the reports
    it sends; every write is exactly that long.
    """

    def __init__(self, path):
        self.size = MIN_MSG_SIZE
        if hasattr(hid, "Device"):  # "hid" package
            self._dev = hid.Device(path=path)
            self._pyhidapi = True
        else:  # "hidapi" package
            self._dev = hid.device()
            self._dev.open_path(path)
            self._pyhidapi = False

    def read(self, timeout_ms):
        """One report as sent (its length is the report size), padded to at least 32 bytes."""
        data = self._dev.read(MAX_MSG_SIZE, timeout_ms)
        if not data:
            return b""
        return bytes(data).ljust(MIN_MSG_SIZE, b"\0")

    def learn_size(self, size):
        if MIN_MSG_SIZE <= size <= MAX_MSG_SIZE and size != self.size:
            log("relatórios de %d bytes" % size)
            self.size = size

    @property
    def chunk_max(self):
        return self.size - 5

    def write(self, payload):
        if len(payload) > self.size:
            raise ValueError("mensagem de %d bytes, relatório de %d" % (len(payload), self.size))
        report = b"\0" + payload.ljust(self.size, b"\0")  # report ID 0 + one report
        n = self._dev.write(report) if self._pyhidapi else self._dev.write(list(report))
        if n is not None and n < 0:
            raise OSError("HID write failed")

    def close(self):
        self._dev.close()


def raw_hid_devices():
    return [d for d in hid.enumerate() if d.get("usage_page") == USAGE_PAGE and d.get("usage") == USAGE]


def product_matches(d, product):
    return product.casefold() in (d.get("product_string") or "").casefold()


def find_devices(product):
    return [d for d in raw_hid_devices() if product_matches(d, product)]


def open_device(product):
    announced = False
    while True:
        devices = find_devices(product)
        if devices:
            d = devices[0]
            log("conectado: %s" % (d.get("product_string") or d["path"]))
            return Device(d["path"])
        if not announced:
            log('teclado não encontrado (Raw HID 0xFF60/0x61, produto com "%s"); tentando a cada 2 s' % product)
            announced = True
        time.sleep(2)


def u16(v):
    return struct.pack("<H", v)


def u32(v):
    return struct.pack("<I", v)


def short_name(name):
    """File name in at most NAME_MAX UTF-8 bytes, keeping the extension."""
    raw = name.encode("utf-8")
    if len(raw) <= NAME_MAX:
        return raw
    stem, ext = os.path.splitext(name)
    ext_raw = ext.encode("utf-8")[: NAME_MAX // 2]
    stem_raw = stem.encode("utf-8")[: NAME_MAX - len(ext_raw)]
    return stem_raw.decode("utf-8", "ignore").encode("utf-8") + ext_raw


# ---------- pull: this host -> keyboard ----------


def load_payload():
    """(payload, kind, name, queued_path) for the next pull."""
    if QUEUED_FILE.exists():
        path = Path(QUEUED_FILE.read_text().strip())
        if path.is_file():
            return path.read_bytes(), KIND_FILE, short_name(path.name), path
        log("arquivo na fila sumiu: %s" % path)
        QUEUED_FILE.unlink(missing_ok=True)
    out = subprocess.run(["pbpaste"], capture_output=True, env=UTF8_ENV, check=False).stdout
    return out, KIND_TEXT, b"", None


def wait_reply(dev, tag, timeout_s):
    """ACK/NACK for our tag, or None on timeout."""
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        msg = dev.read(200)
        if msg and msg[0] in (KB_ACK, KB_NACK) and msg[1] == tag:
            return msg
    return None


def nack_text(msg):
    return NACK_REASONS.get(msg[2], "motivo %d" % msg[2])


def handle_pull(dev, msg, delay_s):
    if msg[1] != PROTOCOL_VERSION:
        err = "pull: o teclado fala o protocolo v%d e este agente o v%d; atualize o %s" % (
            msg[1],
            PROTOCOL_VERSION,
            "agente" if msg[1] > PROTOCOL_VERSION else "firmware",
        )
        log(err)
        notify(err)
        return
    dev.learn_size(msg[6] or len(msg))
    max_len = struct.unpack_from("<I", msg, 2)[0] or LIMIT
    payload, kind, name, queued = load_payload()
    what = "arquivo %s" % queued.name if queued else "clipboard"

    if not payload:
        log("pull: %s vazio, nada enviado" % what)
        return
    if len(payload) > max_len:
        err = "pull: %s tem %d bytes, acima do limite de %d bytes do teclado; nada enviado" % (
            what,
            len(payload),
            max_len,
        )
        log(err)
        notify(err)
        return

    tag = random.randint(1, 255)
    log("pull: enviando %s (%d bytes)" % (what, len(payload)))
    dev.write(bytes([HOST_BEGIN, tag, kind]) + u32(len(payload)) + bytes([len(name)]) + name)
    chunk_max = dev.chunk_max
    for seq, off in enumerate(range(0, len(payload), chunk_max)):
        chunk = payload[off : off + chunk_max]
        dev.write(bytes([HOST_CHUNK, tag]) + u16(seq) + bytes([len(chunk)]) + chunk)
        early = dev.read(1)  # 1 ms: with timeout 0, cython-hidapi blocks
        if early and early[0] == KB_NACK and early[1] == tag:
            log("pull: teclado recusou: %s" % nack_text(early))
            notify("teclado recusou: %s" % nack_text(early))
            return
        if delay_s:
            time.sleep(delay_s)
    dev.write(bytes([HOST_END, tag]) + u32(zlib.crc32(payload)))

    reply = wait_reply(dev, tag, WINDOW_S)
    if reply is None:
        log("pull: sem resposta do teclado")
    elif reply[0] == KB_ACK:
        log("pull: teclado confirmou %d bytes" % struct.unpack_from("<I", reply, 2)[0])
        notify("%s no teclado (%d bytes)" % (what, len(payload)))
        if queued:
            QUEUED_FILE.unlink(missing_ok=True)
    else:
        log("pull: teclado recusou: %s" % nack_text(reply))
        notify("teclado recusou: %s" % nack_text(reply))


# ---------- relay: keyboard -> this host ----------


class Relay:
    """A &clip_send transfer being received.

    Go-back-N: the keyboard sends up to `window` chunks (SEND_BEGIN [31]) past the last seq we
    confirmed and waits for SEND_WINDOW with the next seq we expect. We send it after every `window`
    chunks in order and at the end; on a gap, once, right away (the keyboard rewinds to that seq);
    and when the keyboard goes back to a seq we already have (it missed our ack). Out-of-order chunks
    are dropped.
    """

    def __init__(self, msg, chunk_max):
        self.chunk_max = chunk_max
        self.tag = msg[1]
        self.kind = msg[2]
        self.total = struct.unpack_from("<I", msg, 3)[0]
        nl = min(msg[7], NAME_MAX)
        self.name = bytes(msg[8 : 8 + nl]).decode("utf-8", "replace")
        self.window = msg[31]  # 0: a keyboard without flow control; no acks
        self.chunks = -(-self.total // chunk_max)
        self.data = bytearray()
        self.expected = 0  # next seq we need
        self.last_ack = 0  # seq in our last SEND_WINDOW
        self.last_seq = -1  # seq of the last chunk seen
        self.gap_acked = False  # already asked for `expected` in this run of the keyboard
        self.ok = self.total <= LIMIT
        self.last = time.monotonic()

    def ack(self, dev):
        if self.window:
            dev.write(bytes([HOST_SEND_WINDOW, self.tag]) + u16(self.expected))
            self.last_ack = self.expected

    def chunk(self, dev, msg):
        seq = struct.unpack_from("<H", msg, 2)[0]
        n = msg[4]
        self.last = time.monotonic()
        if not self.ok:
            return
        rewound = seq <= self.last_seq  # the keyboard started sending again from an earlier seq
        self.last_seq = seq
        if rewound:
            self.gap_acked = False

        if seq == self.expected:
            if n == 0 or n > self.chunk_max or len(self.data) + n > self.total:
                self.ok = False
                return
            self.data += msg[5 : 5 + n]
            self.expected += 1
            self.gap_acked = False
            if self.expected - self.last_ack >= self.window or self.expected == self.chunks:
                self.ack(dev)
        elif seq > self.expected:
            if not self.gap_acked:
                self.gap_acked = True
                self.ack(dev)
        elif rewound:
            self.ack(dev)


def unique_path(name):
    base = os.path.basename(name).lstrip(".") or time.strftime("clip-%Y%m%d-%H%M%S.bin")
    path = DOWNLOADS / base
    stem, ext = os.path.splitext(base)
    i = 1
    while path.exists():
        path = DOWNLOADS / ("%s (%d)%s" % (stem, i, ext))
        i += 1
    return path


def deliver(relay):
    data = bytes(relay.data)
    if relay.kind == KIND_FILE:
        DOWNLOADS.mkdir(exist_ok=True)
        path = unique_path(relay.name)
        path.write_bytes(data)
        return "arquivo salvo em %s" % path
    subprocess.run(["pbcopy"], input=data, env=UTF8_ENV, check=True)
    return "clipboard atualizado (%d bytes)" % len(data)


def handle_send_end(dev, relay, msg):
    crc = struct.unpack_from("<I", msg, 2)[0]
    if relay.ok and len(relay.data) == relay.total and zlib.crc32(relay.data) == crc:
        try:
            result = deliver(relay)
        except (OSError, subprocess.CalledProcessError) as e:
            log("relay: falha ao gravar: %s" % e)
            dev.write(bytes([HOST_SEND_NACK, relay.tag, 0]))
            return
        dev.write(bytes([HOST_SEND_ACK, relay.tag]))
        log("relay: " + result)
        notify(result)
    else:
        log("relay: dados incompletos ou CRC errado; pedindo reenvio")
        dev.write(bytes([HOST_SEND_NACK, relay.tag, 5]))


# ---------- commands ----------


def run(dev, delay_s):
    relay = None
    while True:
        msg = dev.read(500)
        if relay and time.monotonic() - relay.last > WINDOW_S:
            log("relay: interrompido, descartado")
            relay = None
        if not msg:
            continue
        cmd = msg[0]
        if cmd == KB_PULL_REQUEST:
            handle_pull(dev, msg, delay_s)
        elif cmd == KB_SEND_BEGIN:
            dev.learn_size(len(msg))
            relay = Relay(msg, dev.chunk_max)
            log("relay: recebendo %d bytes%s" % (relay.total, " (%s)" % relay.name if relay.name else ""))
            if not relay.ok:
                log("relay: acima do limite de %d bytes" % LIMIT)
                dev.write(bytes([HOST_SEND_NACK, relay.tag, 2]))
                relay = None
        elif cmd == KB_SEND_CHUNK and relay and msg[1] == relay.tag:
            relay.chunk(dev, msg)
        elif cmd == KB_SEND_END and relay and msg[1] == relay.tag:
            handle_send_end(dev, relay, msg)
            relay = None


def cmd_daemon(args):
    delay_s = args.delay_ms / 1000.0
    while True:
        dev = open_device(args.product)
        try:
            run(dev, delay_s)
        except (OSError, IOError, ValueError) as e:
            log("dispositivo perdido: %s" % e)
        finally:
            try:
                dev.close()
            except Exception:
                pass
        time.sleep(2)


def cmd_send_file(args):
    path = Path(args.path).expanduser().resolve()
    if not path.is_file():
        sys.exit("clip-agent: %s não é um arquivo" % path)
    size = path.stat().st_size
    if size > LIMIT:
        sys.exit(
            "clip-agent: %s tem %d bytes; o limite do teclado é %d bytes (32 KB). "
            "Para arquivos maiores use a rede (AirDrop, LocalSend, scp)." % (path.name, size, LIMIT)
        )
    if size == 0:
        sys.exit("clip-agent: %s está vazio" % path.name)
    STATE_DIR.mkdir(exist_ok=True)
    QUEUED_FILE.write_text(str(path))
    shown = short_name(path.name).decode("utf-8", "ignore")
    print("na fila: %s (%d bytes, nome %s). Aperte &clip_pull no teclado." % (path, size, shown))


def cmd_list(args):
    devices = raw_hid_devices()
    matches = [d for d in devices if product_matches(d, args.product)]
    others = [d for d in devices if not product_matches(d, args.product)]
    if not matches:
        print('nenhum dispositivo Raw HID 0xFF60/0x61 com "%s" no nome do produto' % args.product)
    for d in matches:
        print("%s  %s" % (d.get("product_string"), d["path"]))
    if others:
        print(
            '\n%d outro(s) Raw HID 0xFF60/0x61 ignorado(s) pelo filtro "%s": %s'
            % (len(others), args.product, ", ".join(str(d.get("product_string")) for d in others))
        )
    print('\nfiltro: --product "%s" (padrão "%s"); --product "" aceita qualquer nome' % (args.product, PRODUCT))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    product = argparse.ArgumentParser(add_help=False)
    product.add_argument(
        "--product",
        default=PRODUCT,
        help='só teclados cujo nome de produto contém este texto (padrão "%s"; "" aceita qualquer um)' % PRODUCT,
    )
    p = sub.add_parser("daemon", parents=[product], help="responde aos pulls e recebe relays")
    p.add_argument("--delay-ms", type=float, default=2.0, help="pausa entre blocos enviados (padrão 2)")
    p.set_defaults(func=cmd_daemon)
    p = sub.add_parser("send-file", help="põe um arquivo na fila para o próximo &clip_pull")
    p.add_argument("path")
    p.set_defaults(func=cmd_send_file)
    p = sub.add_parser("list", parents=[product], help="lista os teclados encontrados")
    p.set_defaults(func=cmd_list)
    args = parser.parse_args()
    try:
        args.func(args)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
