import json
import queue
import re
import threading
import time
from datetime import datetime, timezone
from pathlib import Path

import serial



RATES = [24, 54, 72.2, 114.7, 150]


def main():
    import argparse
    parser = argparse.ArgumentParser(description="Query two C61 PHY probe images and measure encrypted unicast")
    parser.add_argument("port1")
    parser.add_argument("port2")
    parser.add_argument("out", type=Path)
    parser.add_argument("--he-only", action="store_true")
    args = parser.parse_args()
    if args.port1 == args.port2:
        parser.error("two distinct ports required")
    ports_by_node = {1: args.port1, 2: args.port2}
    args.out.mkdir(exist_ok=False)
    events = queue.Queue()
    ports = {}
    files = {}
    result = {'ports': ports_by_node, 'rates_mbps': RATES, 'rounds': [], 'error': None}

    def reader(node):
        try:
            while True:
                raw = ports[node].readline()
                if raw:
                    files[node].write(raw)
                    files[node].flush()
                    events.put((node, raw.decode('utf-8', 'replace').strip()))
        except Exception as exc:
            events.put((node, f'READER_ERROR {exc!r}'))

    def wait_for(prefix, nodes, timeout=45):
        pending = set(nodes)
        found = {}
        deadline = time.monotonic() + timeout
        while pending:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f'{prefix}: missing nodes {sorted(pending)}')
            try:
                node, line = events.get(timeout=remaining)
            except queue.Empty:
                raise TimeoutError(f'{prefix}: missing nodes {sorted(pending)}')
            if line.startswith('READER_ERROR'):
                raise RuntimeError(f'node {node}: {line}')
            if node in pending and prefix in line:
                line = line[line.index(prefix):]
                found[node] = line
                pending.remove(node)
        return found

    def send(node, command):
        ports[node].write((command + '\n').encode('ascii'))
        ports[node].flush()

    try:
        for node, port in ports_by_node.items():
            files[node] = (args.out / f'node{node}.log').open('wb')
            ports[node] = serial.Serial(port, 115200, timeout=0.2, write_timeout=5)
            threading.Thread(target=reader, args=(node,), daemon=True).start()
        for node in ports_by_node:
            send(node, '?')
        result['ready'] = wait_for('PHY_READY', ports_by_node, timeout=60)
        for node, line in result['ready'].items():
            if line != f'PHY_READY node={node}':
                raise RuntimeError(f'wrong firmware or port assignment: {line}')
        for order in (([3], [3]) if args.he_only else (list(range(5)), list(reversed(range(5))))):
            round_result = []
            result['rounds'].append(round_result)
            for idx in order:
                entry = {'index': idx, 'mbps': RATES[idx], 'directions': []}
                round_result.append(entry)
                for node in ports_by_node:
                    send(node, str(idx))
                cfg = wait_for('PHY_CFG', ports_by_node)
                entry['config'] = cfg
                if any(not re.search(rf'\bslot={idx}\b', line) for line in cfg.values()):
                    raise RuntimeError(f'unexpected configuration: {cfg}')
                if not all(re.search(r'\brc=0\b', line) for line in cfg.values()):
                    entry['skipped'] = True
                    continue
                for tx, rx in ((1, 2), (2, 1)):
                    send(tx, 'T')
                    tx_line = wait_for('PHY_TX', [tx])
                    if not re.search(rf'\bslot={idx}\b', tx_line[tx]):
                        raise RuntimeError(f'transmit error: {tx_line[tx]}')
                    send(rx, 'R')
                    rx_line = wait_for('PHY_RX', [rx])
                    entry['directions'].append({'tx_node': tx, 'tx': tx_line[tx], 'rx_node': rx, 'rx': rx_line[rx]})
                print(f'round={len(result["rounds"])} rate={RATES[idx]} complete', flush=True)
    except Exception as exc:
        result['error'] = repr(exc)
        print(f'ERROR: {exc!r}', flush=True)
        raise
    finally:
        result['finished_at'] = datetime.now(timezone.utc).isoformat()
        (args.out / 'capture.json').write_text(json.dumps(result, indent=2), encoding='utf-8')
        for port in ports.values():
            port.close()
        for file in files.values():
            file.close()


if __name__ == '__main__':
    main()
