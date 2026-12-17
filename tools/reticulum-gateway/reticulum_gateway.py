#!/usr/bin/env python3
"""reticulum_gateway.py -- JPEQ Lite telegrams to Reticulum/LXMF.

Runs on the old JPEQ PC.  It subscribes to the Meshtastic MQTT
channel JPEQ Lite already publishes to, takes broadcast text
packets from the Lite node, and forwards each telegram unchanged
as an LXMF message to the configured subscriber addresses.
No firmware change and no telegram format change: the English
fixed text is forwarded byte for byte.

Wire decoding reuses ../yn-r-mqtt/yn_r_mqtt.py (proven against
the firmware form).  Broker/channel settings come from that
client's config file; this gateway's own config only adds the
Lite node id, the channel name and the LXMF subscribers.
Secrets stay in config files on the PC, never in this file.

Reticulum (RNS + LXMF) is imported only when actually sending;
without it, or with --dry-run, telegrams are appended to a
JSONL queue file so nothing is lost and the path can be tested
before RNS is installed.

  python3 reticulum_gateway.py --config gateway.json --dry-run
  python3 reticulum_gateway.py --config gateway.json
  echo '[[TEST]] hello' | python3 reticulum_gateway.py \
      --config gateway.json --stdin --dry-run
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(
    os.path.abspath(__file__)), "..", "yn-r-mqtt"))
import yn_r_mqtt as ym  # noqa: E402


class Gateway:
    def __init__(self, cfg: dict, dry_run: bool = False):
        self.lite_node = ym.parse_node_id(cfg["lite_node"])
        self.subscribers = list(cfg.get("subscribers", []))
        self.queue_path = cfg.get("queue_path",
                                  "reticulum-queue.jsonl")
        self.dry_run = dry_run
        self.seen = []          # (from_node, packet_id), FIFO cap
        self._lxmf = None       # (router, identity) lazy

    # -- telegram intake -------------------------------------------
    def accept_packet(self, pkt) -> str | None:
        """Telegram text to forward, or None to drop."""
        if pkt is None or pkt.data is None:
            return None
        if pkt.from_node != self.lite_node:
            return None
        if pkt.to_node != ym.BROADCAST:
            return None
        if pkt.data.portnum != ym.PORT_TEXT:
            return None
        key = (pkt.from_node, pkt.packet_id)
        if pkt.packet_id and key in self.seen:
            return None  # LoRa/MQTT duplicate of the same packet
        if pkt.packet_id:
            self.seen.append(key)
            del self.seen[:-512]
        text = pkt.data.payload.decode("utf-8", "replace")
        return text or None

    # -- LXMF delivery ----------------------------------------------
    def _lxmf_router(self):
        if self._lxmf is None:
            import LXMF  # noqa: N813  (installed on the old PC)
            import RNS
            reticulum = RNS.Reticulum()
            identity = RNS.Identity()
            router = LXMF.LXMRouter(identity=identity,
                                    storagepath="lxmf-storage")
            router.register_delivery_identity(identity)
            self._lxmf = (RNS, LXMF, router, identity, reticulum)
        return self._lxmf

    def deliver(self, text: str) -> int:
        """Send to every subscriber; returns deliveries made.
        Dry-run / no RNS: queue to JSONL instead (returns 0)."""
        if self.dry_run or not self.subscribers:
            self._queue(text)
            return 0
        try:
            RNS, LXMF, router, identity, _ = self._lxmf_router()
        except ImportError:
            self._queue(text)
            return 0
        sent = 0
        for addr in self.subscribers:
            dest_hash = bytes.fromhex(addr)
            destination = RNS.Destination(
                RNS.Identity.recall(dest_hash), RNS.Destination.OUT,
                RNS.Destination.SINGLE, "lxmf", "delivery")
            message = LXMF.LXMessage(
                destination, identity, text,
                title="JPEQ Lite",
                desired_method=LXMF.LXMessage.OPPORTUNISTIC)
            router.handle_outbound(message)
            sent += 1
        return sent

    def _queue(self, text: str) -> None:
        record = {"ts": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
                  "subscribers": self.subscribers, "text": text}
        with open(self.queue_path, "a", encoding="utf-8") as f:
            f.write(json.dumps(record, ensure_ascii=False) + "\n")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--config", required=True)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--stdin", action="store_true",
                    help="forward lines from stdin (test/manual)")
    args = ap.parse_args()
    cfg = json.load(open(args.config))
    gateway = Gateway(cfg, dry_run=args.dry_run)
    if args.stdin:
        for line in sys.stdin:
            text = line.rstrip("\n")
            if text:
                n = gateway.deliver(text)
                print(f"forwarded ({n} LXMF): {text}")
        return 0
    mesh_args = argparse.Namespace(
        config=cfg["yn_r_config"], from_meshchat_cfg=None,
        from_send_config_h=None, to=None,
        channel=None)
    mesh_cfg = ym.load_config(mesh_args)
    channel = mesh_cfg.channel_by_name(cfg.get("channel",
                                               "JPEQLITE"))
    client = ym.MqttClient(mesh_cfg.host, mesh_cfg.port,
                           mesh_cfg.tls, mesh_cfg.username,
                           mesh_cfg.password,
                           "jpeqlite-reticulum-gateway",
                           mesh_cfg.keepalive_sec)
    client.connect()
    client.subscribe([mesh_cfg.topic(channel.name, 0).rsplit("/", 1)[0]
                      + "/+"])
    print("gateway listening; Ctrl-C to stop")
    try:
        while True:
            item = client.poll(30)
            if item is None:
                continue
            _topic, payload = item
            pkt = ym.decode_envelope(payload, mesh_cfg.channels)
            text = gateway.accept_packet(pkt)
            if text:
                n = gateway.deliver(text)
                print(f"forwarded ({n} LXMF): {text}")
    except KeyboardInterrupt:
        client.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
