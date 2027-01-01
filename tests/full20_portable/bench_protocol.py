"""Shared strict wire schema for benchmark version 2 (not WCP's wire protocol)."""
import re


VERSION = 2
READY_FIELDS = ("node version idf source sdk sdkconfig suite firmware app count warm "
                "moves cold mode channel master frame")
FIELDS = {
    "READY": READY_FIELDS,
    "BEGIN": READY_FIELDS + " nonce",
    "LINK": ("node frame stride single max_message compact secure control_phy data_phy "
             "control_window data_window rx_depth timeout_ms credit_wait multi_rto "
             "feedback_priority control_guard owner_prio"),
    "TOTAL": ("node tx rx retries fast fragment mac_failed dropped auth_failed ctrl_wait_ms "
              "data_wait_ms feedback_late avoided min_heap largest min_psram stack loader_stack "
              "feedback_matched feedback_late_ack feedback_late_window cb_rate6 cb_rate24 "
              "cb_rate_other cb_rate_unknown phy_changes phy_drain_wait_us phy_drain_busy pending credit_timing avoid_tracking"),
    "STAGE": ("node case i open_us plan_us lookup_us pulls radio_us wait_us erase_us write_us "
              "verify_us commit_us map_us pipeline fallback bounce bounce_fallback sectors internal external"),
    "DMA": ("node i configured eligible submitted completed bytes fallback_bytes timeouts "
            "setup_failures submit_failures wait_us"),
    "SAMPLE": "node case bytes ops i us retry fast mac_fail busy queue_ms",
    "END": "node nonce status reason",
}
STRING_FIELDS = {"case", "idf", "status", "mode", "nonce", "source",
                 "sdk", "sdkconfig", "suite", "firmware", "app"}
HASH_FIELDS = ("sdk", "sdkconfig", "suite", "firmware", "app")
LINK_PROFILE = {
    "frame": 1470, "stride": 1438, "single": 1442, "max_message": 8192,
    "compact": 1, "secure": 1, "control_phy": 24, "data_phy": 24,
    "control_window": 2, "data_window": 4, "rx_depth": 16, "timeout_ms": 1000,
    "credit_wait": 1, "multi_rto": 0, "feedback_priority": 0, "control_guard": 0,
    "owner_prio": 5,
}


def require(condition, why):
    if not condition:
        raise ValueError(why)


def hex_id(value, width):
    return isinstance(value, str) and re.fullmatch(rf"[0-9a-f]{{{width}}}", value) is not None


def parse_record(line, where="serial"):
    # SDK/ROM messages are not part of the benchmark protocol. A line beginning
    # BENCH_ must be complete and exact, never partially matched.
    if not line.startswith("BENCH_"):
        return None
    fields = line[6:].split()
    require(bool(fields) and fields[0] in FIELDS, f"{where}: unknown record")
    tag, *tokens = fields
    require(all(t.count("=") == 1 and t.split("=", 1)[1] for t in tokens),
            f"{where}: malformed {tag}")
    row = dict(t.split("=", 1) for t in tokens)
    require(len(row) == len(tokens) and set(row) == set(FIELDS[tag].split()),
            f"{where}: missing, duplicate or unknown {tag} fields")
    for key, value in row.items():
        if key in STRING_FIELDS:
            continue
        # END's error reason is signed (a failure still invalidates the run).
        pattern = r"-?[0-9]+" if key == "reason" else r"[0-9]+"
        require(re.fullmatch(pattern, value) is not None and len(value) <= 21,
                f"{where}: invalid {key}")
        row[key] = int(value)
        require((-2**31 <= row[key] < 2**31) if key == "reason" else 0 <= row[key] < 2**64,
                f"{where}: out-of-range {key}")
    require(row["node"] in (1, 2), f"{where}: invalid node")
    return tag, row


def validate_ready(row, node):
    require(isinstance(row, dict) and set(row) == set(READY_FIELDS.split()),
            "invalid READY identity")
    require(all(type(row[k]) is int for k in READY_FIELDS.split() if k not in STRING_FIELDS),
            "invalid READY numeric types")
    require(row["node"] == node and row["version"] == VERSION, "wrong node/version")
    require(hex_id(row["source"], 40) and row["source"] != "0" * 40, "invalid source hash")
    require(all(hex_id(row[k], 64) and row[k] != "0" * 64 for k in HASH_FIELDS),
            "invalid build hash")
    require(isinstance(row["idf"], str) and
            re.fullmatch(r"v6\.1\.1(?:[-+][0-9A-Za-z.+_-]+)?", row["idf"]) is not None,
            "unsupported ESP-IDF version")
    require(row["mode"] in {"network", "full"} and
            row["count"] == 200 and row["warm"] == 3 and row["moves"] == 100 and
            row["cold"] == (3 if row["mode"] == "full" else 0) and
            row["master"] == 1 and row["frame"] == 1470 and
            1 <= row["channel"] <= 14, "incompatible workload")


def validate_ready_pair(ready, source, mode):
    require(isinstance(ready, dict) and set(ready) == {"1", "2"}, "missing READY pair")
    for n in (1, 2):
        validate_ready(ready[str(n)], n)
        require(ready[str(n)]["source"] == source and ready[str(n)]["mode"] == mode,
                "unexpected source or mode")
    common = [{k: v for k, v in ready[str(n)].items() if k not in {"app", "node"}}
              for n in (1, 2)]
    require(common[0] == common[1], "incompatible READY pair")
    require(ready["1"]["app"] != ready["2"]["app"], "same build hash on both roles")
    return common[0]
