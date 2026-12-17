#!/usr/bin/env python3
"""Host simulation twin of latency_sim.cpp: the equivalent EEW processing
work (JSON parse -> dictionary lookup -> render -> packet build) in
Python, as the current JPEQ does it. Measures THIS host, not the FunOS
production machine and not an ESP32-S3. Network/TLS/LoRa excluded.
"""
import json
import statistics
import time

FRAME = (
    '{"type":"eew","event_id":"20261213055200","serial":3,'
    '"is_final":false,"is_cancel":false,"origin_time":"05:51:58",'
    '"hypocenter_code":350,"hypocenter_name":"Chiba-ken Toho-oki",'
    '"magnitude":6.1,"depth_km":40,"max_intensity":"5+",'
    '"areas":[{"code":120,"name":"Chiba-ken Hokuto-bu",'
    '"intensity":"5+"},{"code":121,"name":"Chiba-ken Nanbu",'
    '"intensity":"5-"},{"code":130,"name":"Ibaraki-ken Nanbu",'
    '"intensity":"4"}]}'
)


def percentile(sorted_vals, p):
    # Nearest-rank, identical definition to latency_stats.hpp.
    import math

    rank = math.ceil(p / 100.0 * len(sorted_vals))
    return sorted_vals[max(1, min(rank, len(sorted_vals))) - 1]


def main():
    dictionary = {i: f"Area-name-number-{i}" for i in range(5000)}
    dictionary[350] = "Off the east coast of Chiba Prefecture"
    dictionary[120] = "Northeastern Chiba Prefecture"
    dictionary[121] = "Southern Chiba Prefecture"
    dictionary[130] = "Southern Ibaraki Prefecture"

    iterations = 20000
    samples_us = []
    total_bytes = 0
    for _ in range(iterations):
        t0 = time.perf_counter_ns()
        msg = json.loads(FRAME)
        text = (
            f"[[EEW]] #{msg['serial']} {dictionary[msg['hypocenter_code']]} "
            f"M{msg['magnitude']:.1f} depth {msg['depth_km']}km "
            f"max {msg['max_intensity']} / "
            + " ".join(dictionary[a["code"]] for a in msg["areas"])
        )
        packet = b"\x01\x02" + text.encode("utf-8")[:198]
        t1 = time.perf_counter_ns()
        total_bytes += len(packet)
        samples_us.append((t1 - t0) // 1000)

    samples_us.sort()
    print(
        f"Python host sim: n={len(samples_us)} "
        f"median={percentile(samples_us, 50)}us "
        f"p95={percentile(samples_us, 95)}us "
        f"p99={percentile(samples_us, 99)}us "
        f"max={samples_us[-1]}us mean={statistics.fmean(samples_us):.1f}us "
        f"(packet bytes total {total_bytes})"
    )


if __name__ == "__main__":
    main()
