#!/usr/bin/env python3
"""Offline WCP policy board-probe analysis (anonymous numeric CSV).

Uses local per-operation microsecond timing, nearest-rank P50/P95/P99;
failed attempts remain in denominators, not the success-only latency sample.
Provider windows include START/END service handshakes and do not share a
time origin with the requester. Never subtract different boards' clocks.
Type counters represent software WCP frames, not PHY frames/automatic MAC
retries. A clean CODE_DATA RX count of 49/46 is only evidence when the
negotiated shape and retransmission observations match.
"""
import argparse
import csv
from collections import defaultdict
import math
import re
from pathlib import Path
import statistics
import sys

WINDOW_STR = ("idle","complete","drained","provider")
OPS = {1:"p0_echo",2:"ram4k",3:"wcode64k"}
FEATURE = {1:"time",2:"page_plan",3:"guard",4:"wake",5:"phy_fixed_control",6:"phy_fixed_data",7:"phy_busy_lease",8:"feedback_grace",9:"lane_preflight",10:"fixed24_wake",11:"multi_rto",12:"feedback_priority",13:"credit_wait",14:"adaptive_combo"}
PHY_WINDOW = ("control_on_control","control_on_data","data_on_control","data_on_data",
              "lease_reused","feedback_on_data","business_p0_on_data","maintenance_on_data",
              "rate_changes_feedback","rate_changes_business","rate_changes_maintenance","rate_changes_data",
              "policy_changes","custom_phy_tx","pending_end")
PHY_PHASE = ("selected_phy","frame_limit","stride","single","max_message","compact","secure")
PHY_CB = ("cb_rate6","cb_rate24","cb_rate_other","cb_rate_unknown","cb_fail6","cb_fail24","cb_fail_other","cb_fail_unknown")
RELIABILITY_PHASE=("feedback_grace_ms","lane_preflight","coalesced_wake")
RELIABILITY=("retry_single","retry_multi","retry_fast","retry_deadline_single","retry_deadline_multi",
    "retry_multi_full_sent","retry_multi_progress","retry_multi_no_progress","retry_submit_error",
    "retry_late_ms_total","retry_late_ms_max_lifetime","retry_rto_ms_total","retry_rto_ms_max_lifetime",
    "feedback_grace_applied","feedback_grace_ms_total",
    "rtt_samples","rtt_sample_ms_total","rtt_sample_ms_max_lifetime","rtt_hist0","rtt_hist1","rtt_hist2","rtt_hist3","rtt_hist4","rtt_hist5",
    "rto_sample_ms_total","rto_sample_ms_max_lifetime","rx_fragment_fresh","rx_fragment_duplicate","rx_replay_duplicate",
    "rx_complete_messages","rx_assembly_busy","feedback_generated_ack","feedback_generated_window","feedback_generated_nack","feedback_enqueue_failed",
    "preflight_p0","preflight_p1","preflight_p2","preflight_control","feedback_ack_sent","feedback_ack_wait_ms_total",
    "feedback_ack_wait_ms_max_lifetime","feedback_window_sent","feedback_window_wait_ms_total","feedback_window_wait_ms_max_lifetime")
RELIABILITY_DRIVER=("window_busy_p0","window_busy_p1","window_busy_p2","window_busy_feedback","window_busy_business","window_busy_maintenance",
    "window_blocked_us","cb_rate6","cb_rate24","cb_rate_other","cb_rate_unknown","cb_fail6","cb_fail24","cb_fail_other","cb_fail_unknown",
    "window_preflight_p0","window_preflight_p1","window_preflight_p2","window_preflight_feedback","window_preflight_business","window_preflight_maintenance",
    "callback_gap_samples","callback_gap_us_total","callback_gap_us_max_lifetime","rx_queue_samples","rx_queue_us_total","rx_queue_us_max_lifetime")
ADAPTIVE_PHASE=("multi_rto","feedback_priority","credit_wait","warmup_ops","warmup_rounds","warmup_requests","warmup_responses")
ADAPTIVE_RTO=("class_index","rto_start_ms","rto_end_ms","rtt_samples","rtt_ms_total","rtt_ms_max_lifetime",
              "rto_ms_total","rto_ms_max_lifetime","karn_skips","window_samples","terminal_samples","rto_backoffs")
ADAPTIVE_FEEDBACK=("multi_probe_sent","multi_probe_deferred","multi_probe_feedback",
    "feedback_priority_overtakes","feedback_priority_fairness","feedback_gap_reports","feedback_quiet_reports","feedback_progress_reports",
    "credit_wait_armed","credit_wait_suppressed","credit_wait_released","credit_wake_markers_skipped",
    "feedback_observed","feedback_retry_ordered","feedback_retry_late_ack","feedback_retry_late_window","feedback_retry_ambiguous",
    "feedback_dispatch_us_total","feedback_dispatch_us_max_lifetime")
OPTIONAL = {"phase":("boundary_retries",)+PHY_PHASE+RELIABILITY_PHASE+ADAPTIVE_PHASE,"window":PHY_WINDOW+PHY_CB}
NUMERIC = {
    "start": ("role","phases","samples","pairs","features"),
    "export_done": ("role","phases","ops","version"),
    "adaptive_rto": ("role","phase")+ADAPTIVE_RTO,
    "adaptive_feedback": ("role","phase")+ADAPTIVE_FEEDBACK,
    "setup": ("role","control_phy","data_phy","control_window","data_window","initial_phy"),
    "reliability": ("role","phase")+RELIABILITY,
    "reliability_driver": ("role","phase")+RELIABILITY_DRIVER,
    "phase": ("role","phase","feature","candidate","mixed","pair","p0","page","code","failures",
              "provider_requests","provider_responses"),
    "window": ("role","phase","us","tx","rx","tx_bytes","rx_bytes","retries","busy_windows","control_boosts","timeouts","rejected","tx_errors","mac_ok","mac_failed","rx_dropped",
               "ack_items","window_items","time_req","time_reply","new_frag","retried_frag","fast_frag",
               "submit_busy","control_full","q0_ms","q1_ms","q2_ms","q0_peak_lifetime","q1_peak_lifetime",
               "q2_peak_lifetime","reassembly_peak_lifetime","min_internal","largest_internal_end",
               "min_psram","owner_steps","owner_idle_steps","wake_requests","wake_coalesced","phy_drain_busy",
               "window_busy","sdk_busy","phy_changes","can_send_blocked","wake_marker_full","rx_queue_full",
               "rx_pool_empty","phy_drain_wait_us","tx_free_end","rx_free_end","large_free_end","control_end",
               "p0_end","p1_end","p2_end"),
    "type": ("role","phase","type","tx","rx"),
    "op": ("role","phase","op","seq","status","us","bytes","rounds","code_frames"),
    "result": ("role","pass","reason","phases","failures","overflow","ops"),
}


def recover_watchdog_split(text):
    # A nonfatal IDLE watchdog can log between printf fragments during the
    # post-measurement USB export. Rejoin only an exact original record
    # prefix and a complete original numeric suffix separated solely by a
    # recognized ESP-IDF watchdog diagnostic. No inferred/missing fields.
    lines=text.splitlines();result=[];recovered=0;i=0
    first=re.compile(r"^will_wcp_v1,op,E \(\d+\) task_wdt: Task watchdog got triggered\.")
    suffix=re.compile(r"^role=[12],phase=\d+,op=[123],seq=\d+,status=\d+,us=\d+,bytes=\d+,rounds=\d+,code_frames=\d+$")
    diagnostic=re.compile(r"^(?:E \(\d+\) task_wdt:|Core  \d+ register dump:|[A-Z][A-Z0-9/ ]{1,10}\s*: 0x[0-9a-fA-F]+|Please enable CONFIG_ESP_SYSTEM_USE_FRAME_POINTER)")
    while i<len(lines):
        line=lines[i]
        if first.match(line):
            for j in range(i+1,min(i+32,len(lines))):
                if suffix.fullmatch(lines[j]):
                    result.append("will_wcp_v1,op,"+lines[j]);recovered+=1;i=j;break
                if not diagnostic.match(lines[j]): break
            else:
                result.append(line);i+=1;continue
            if i!=j or not suffix.fullmatch(lines[j]):result.append(line)
        else:result.append(line)
        i+=1
    return result,recovered


def parse(text):
    rows=defaultdict(list)
    errors=[]
    lines,recovered=recover_watchdog_split(text)
    for line in lines:
        if "will_wcp_v1," not in line:continue
        fields=line[line.index("will_wcp_v1,"):].strip().split(",")
        event=fields[1]
        if event=="FAIL":
            errors.append("firmware_start_fail")
            continue
        if event not in NUMERIC:continue
        raw=dict(x.split("=",1) for x in fields[2:] if "=" in x)
        try:
            row={k:int(raw[k]) for k in NUMERIC[event]+OPTIONAL.get(event,()) if k in raw}
            if event in ("window","type","reliability","reliability_driver","adaptive_rto","adaptive_feedback"):
                if raw.get("which") not in WINDOW_STR: raise ValueError
                row["which"]=raw["which"]
            if event in ("start","result","phase","op","type","setup","reliability","reliability_driver","adaptive_rto","adaptive_feedback","export_done") and any(k not in row for k in NUMERIC[event]):
                raise ValueError
            rows[event].append(row)
        except (ValueError,KeyError):
            errors.append("malformed_"+event)
    if len(rows["start"])!=1 or len(rows["result"])!=1:
        errors.append("missing_or_duplicate_terminal")
    if not rows["start"]:return {},rows,errors
    start=rows["start"][0]
    role=start.get("role")
    if role not in (1,2):errors.append("invalid_role")
    if any(r.get("role")!=role for group in rows.values() for r in group):
        errors.append("role_mismatch")
    if rows["result"]:
        result=rows["result"][0]
        if result.get("pass")!=1 or result.get("reason")!=0 or result.get("failures") or result.get("overflow"):
            errors.append("firmware_result_fail")
        if result.get("phases")!=start.get("phases") or result.get("ops")!=len(rows["op"]):
            errors.append("terminal_counts_mismatch")
    is_adaptive=any(r.get("feature",0)>=11 for r in rows["phase"])
    done=rows["export_done"]
    if is_adaptive or done:
        if len(done)!=1 or not rows["result"]:
            errors.append("missing_or_duplicate_export_done")
        else:
            terminal=rows["result"][0]
            if done[0].get("version")!=1 or any(done[0].get(k)!=terminal.get(k) for k in ("role","phases","ops")):
                errors.append("export_done_counts_mismatch")
    if recovered:rows["recovery"].append({"role":role,"count":recovered})
    return start,rows,errors


def unique(rows,key,errors,label):
    result={}
    for row in rows:
        k=tuple(row[x] for x in key)
        if k in result:errors.append("duplicate_"+label)
        result[k]=row
    return result


def ranked(v,p):
    return v[math.ceil(len(v)*p)-1]


def summary(v):
    if not v:return ["","","","","",""]
    v=sorted(v)
    return [round(statistics.mean(v),3),ranked(v,.5),ranked(v,.95),
            ranked(v,.99),v[-1],round(sum(v),3)]


HEADER=("kind","feature","candidate","mixed","role","pair","metric","n",
        "attempts","failures","mean","p50_nearest_rank","p95_nearest_rank",
        "p99_nearest_rank","max","sum")


def aggregate(inputs):
    errors=[e for _,_,errs in inputs for e in errs]
    by_role={start.get("role"): (start,rows) for start,rows,_ in inputs if start}
    if set(by_role)!={1,2}:return [],[],errors+["need_both_roles"]
    s1,r1=by_role[1];s2,r2=by_role[2]
    if any(s1.get(k)!=s2.get(k) for k in ("phases","samples","pairs","features")):
        errors.append("board_config_mismatch")
    n=s1["phases"];samples=s1["samples"]
    p1=unique(r1["phase"],("phase",),errors,"requester_phase")
    p2=unique(r2["phase"],("phase",),errors,"provider_phase")
    if set(p1)!=set(p2) or set(p1)!={(i,) for i in range(n)}:
        errors.append("missing_phase")
    cells=[(v["feature"],v["mixed"],v["candidate"],v["pair"]) for v in p1.values()]
    features={x[0] for x in cells}
    expected_cells={(f,m,c,i) for f in features for m in (0,1) for c in (0,1) for i in range(s1["pairs"])}
    if len(features)!=s1["features"] or set(cells)!=expected_cells or len(cells)!=len(expected_cells):
        errors.append("missing_or_duplicate_paired_cell")
    families=sum(bool(features&f) for f in ({1,2,3,4},{5,6,7},{8,9,10},{11,12,13,14}))
    if families>1:errors.append("mixed_feature_families")
    if features&{8,9,10,11,12,13,14}:
        for role,(_,rows) in by_role.items():
            setup=rows.get("setup",[])
            expected_setup={"role":role,"control_phy":2,"data_phy":3,"control_window":2,"data_window":4,"initial_phy":2}
            if len(setup)!=1 or setup[0]!=expected_setup:
                errors.append("reliability_startup_phy_audit_missing_or_wrong")
    ops=defaultdict(list); anon=[]
    seen=set()
    for row in r1["op"]:
        k=(row["phase"],row["op"],row["seq"])
        if k in seen:errors.append("duplicate_operation")
        seen.add(k)
        if (row["phase"],) not in p1 or row["op"] not in OPS:
            errors.append("orphan_operation");continue
        ops[row["phase"],row["op"]].append(row)
        phase=p1[row["phase"],]
        anon.append([phase["feature"],phase["candidate"],phase["mixed"],phase["pair"],
                     *[row[k] for k in ("phase","op","seq","status","us","bytes","rounds","code_frames")]])

    windows={role:unique(rows["window"],("phase","which"),errors,"window")
             for role,(_,rows) in by_role.items()}
    types={role:unique(rows["type"],("phase","which","type"),errors,"type")
           for role,(_,rows) in by_role.items()}
    reliability={role:unique(rows["reliability"],("phase","which"),errors,"reliability")
                 for role,(_,rows) in by_role.items()}
    rel_driver={role:unique(rows["reliability_driver"],("phase","which"),errors,"reliability_driver")
                for role,(_,rows) in by_role.items()}
    adaptive_rto={role:unique(rows["adaptive_rto"],("phase","which","class_index"),errors,"adaptive_rto")
                  for role,(_,rows) in by_role.items()}
    adaptive_feedback={role:unique(rows["adaptive_feedback"],("phase","which"),errors,"adaptive_feedback")
                      for role,(_,rows) in by_role.items()}
    grouped=defaultdict(list)
    pair_values=defaultdict(dict)
    window_pairs=defaultdict(dict)
    outputs=[]

    def emit(kind,cfg,role,pair,metric,v,attempts=None,failures=0):
        if attempts is None:attempts=len(v)
        outputs.append([kind,FEATURE.get(cfg[0],cfg[0]),cfg[1],cfg[2],role,pair,metric,
                        len(v),attempts,failures,*summary(v)])

    for (i,),ph in p1.items():
        cfg=(ph["feature"],ph["candidate"],ph["mixed"]);pair=ph["pair"]
        peer=p2.get((i,))
        if not peer:continue
        if any(ph[k]!=peer[k] for k in ("feature","candidate","mixed","pair")):
            errors.append("phase_role_config_mismatch")
        if cfg[0] not in FEATURE or cfg[1] not in (0,1) or cfg[2] not in (0,1):
            errors.append("invalid_phase_mode")
        is_adaptive=cfg[0] in (11,12,13,14)
        is_reliability=cfg[0] in (8,9,10) or is_adaptive
        is_phy=cfg[0] in (5,6,7) or is_reliability
        wanted_mode=2 if is_reliability else (cfg[0]-4 if cfg[1] else 0)
        if is_phy:
            if any(k not in ph or k not in peer for k in PHY_PHASE):
                errors.append("missing_phy_phase_fields")
            elif any(ph[k]!=peer[k] for k in PHY_PHASE):
                errors.append("phy_phase_role_config_mismatch")
            if ph.get("selected_phy")!=wanted_mode or peer.get("selected_phy")!=wanted_mode:
                errors.append("wrong_selected_phy")
            if ph.get("secure")!=1 or peer.get("secure")!=1:
                errors.append("phy_unsecured")
        if is_reliability:
            for meta in (ph,peer):
                if meta.get("feedback_grace_ms") != (20 if cfg[0]==8 and cfg[1] else 0) or meta.get("lane_preflight") != int(cfg[0]==9 and cfg[1]) or meta.get("coalesced_wake") != int(cfg[0]==10 and cfg[1]):
                    errors.append("wrong_reliability_candidate")
        if is_adaptive:
            for meta in (ph,peer):
                if any(k not in meta for k in ADAPTIVE_PHASE):
                    errors.append("missing_adaptive_phase")
                wanted=(int(cfg[1] and cfg[0] in (11,14)),int(cfg[1] and cfg[0] in (12,14)),int(cfg[1] and cfg[0] in (13,14)))
                if tuple(meta.get(k) for k in ("multi_rto","feedback_priority","credit_wait"))!=wanted:
                    errors.append("wrong_adaptive_candidate")
            if (ph.get("warmup_ops")!=2 or ph.get("warmup_rounds",0)<2 or
                peer.get("warmup_requests")!=ph.get("warmup_rounds") or
                peer.get("warmup_responses")!=ph.get("warmup_rounds")):
                errors.append("adaptive_warmup_counts_mismatch")
            if ph.get("frame_limit")==1470 and ph.get("compact")==1 and ph.get("warmup_rounds")!=10:
                errors.append("adaptive_1470_warmup_rounds_not_10")
        for role,meta in ((1,ph),(2,peer)):
            for key in OPTIONAL["phase"]:
                if key in meta:emit("phase",cfg,role,pair,key,[meta[key]])
        total_fail=0
        for op in OPS:
            rows=ops[i,op]
            expected=samples if op==1 else (10 if op==2 else 5) if not cfg[2] else ph["page" if op==2 else "code"]
            if len(rows)!=expected or {r["seq"] for r in rows}!=set(range(expected)):
                errors.append("missing_operation")
            if len(rows)!=ph["p0" if op==1 else "page" if op==2 else "code"]:
                errors.append("phase_op_count_mismatch")
            if cfg[2] and op!=1 and not rows:errors.append("no_bulk_in_mixed")
            bad=[r for r in rows if r["status"]]
            total_fail+=len(bad)
            success=[r for r in rows if not r["status"]]
            want={1:4,2:4096,3:65536}[op]
            if any(r["bytes"]!=want or r["rounds"]!=1 and op!=3 or not r["rounds"] for r in success):
                errors.append("bytes_or_rounds_invalid")
            if any(r["bytes"] for r in bad):errors.append("failed_nonzero_bytes")
            lat=[r["us"] for r in success]
            name=OPS[op]
            emit("block",cfg,1,pair,name+".latency_us",lat,expected,len(bad))
            grouped[cfg,op].extend(rows)
            if lat:
                pair_values[cfg[0],cfg[2],pair,op][cfg[1]]=(ranked(sorted(lat),.95),ranked(sorted(lat),.99))
                if op!=1 and sum(lat):
                    emit("block",cfg,1,pair,name+".service_payload_KiB_s",
                         [sum(r["bytes"] for r in success)*1e6/(1024*sum(lat))],expected,len(bad))
            if op==3:
                emit("block",cfg,1,pair,name+".request_rounds",[r["rounds"] for r in success],expected,len(bad))
                emit("block",cfg,1,pair,name+".rx_code_frames",[r["code_frames"] for r in success],expected,len(bad))
        if total_fail!=ph["failures"]:errors.append("phase_failure_count_mismatch")
        successful=[r for op in OPS for r in ops[i,op] if not r["status"]]
        # Provider application consumption counts accepted service calls,
        # not RF success. When every operation succeeded it should see every
        # P0/PAGE request and every WCODE request in this isolated probe.
        if not total_fail:
            reqs=sum(r["rounds"] for r in successful)
            if peer["provider_requests"]!=reqs or peer["provider_responses"]!=reqs:
                errors.append("provider_operation_count_mismatch")
        for role in (1,2):
            expected_windows=("idle","complete","drained") if role==1 else ("idle","provider")
            for window in expected_windows:
                row=windows[role].get((i,window))
                if not row:
                    errors.append("missing_"+window+"_window");continue
                for key,val in row.items():
                    if key not in ("role","phase","which"):
                        emit("window",cfg,role,pair,window+"."+key,[val])
                if is_phy:
                    if any(k not in row for k in PHY_WINDOW):
                        errors.append("missing_phy_window_fields")
                    else:
                        # Classification is of SDK submit success only; custom
                        # rate is not a valid layered 6/24 test configuration.
                        typed=sum(row[k] for k in PHY_WINDOW[:4])+row["custom_phy_tx"]
                        emit("reconcile",cfg,role,pair,window+".rate_tx_minus_wcp_tx",[typed-row["tx"]])
                        if row["custom_phy_tx"]:
                            errors.append("custom_phy_in_profile_ab")
                        if wanted_mode==0 and (row["control_on_data"] or row["data_on_control"]):
                            errors.append("layered_mode_rate_mismatch")
                        if wanted_mode==1 and (row["control_on_data"] or row["data_on_data"]):
                            errors.append("fixed_control_rate_mismatch")
                        if wanted_mode==2 and (row["control_on_control"] or row["data_on_control"]):
                            errors.append("fixed_data_rate_mismatch")
                        if wanted_mode==3 and (row["data_on_control"] or row["business_p0_on_data"] or row["maintenance_on_data"]):
                            errors.append("unsafe_lease_rate_class")
                        if window in ("drained","provider") and row["pending_end"]:
                            errors.append("phy_boundary_sdk_pending")
                if is_reliability:
                    rel=reliability[role].get((i,window))
                    drv=rel_driver[role].get((i,window))
                    if not rel or not drv:
                        errors.append("missing_reliability_window")
                    else:
                        for cat,record in (("reliability",rel),("reliability_driver",drv)):
                            for k,v in record.items():
                                if k not in ("role","phase","which"):
                                    emit(cat,cfg,role,pair,window+"."+k,[v])
                        # Driver raw send-window rejection and lane preflight
                        # refusal are distinct paths; sum driver observations
                        # only, not WCP's separate accounting of same event.
                        derived={}
                        for lane in range(3):
                            derived[f"window_busy_plus_preflight_p{lane}"]=drv[f"window_busy_p{lane}"]+drv[f"window_preflight_p{lane}"]
                        derived["window_busy_plus_preflight_total"]=sum(derived.values())
                        derived["wcp_preflight_total"]=sum(rel[f"preflight_p{x}"] for x in range(3))
                        derived["wcp_preflight_control_subset"]=rel["preflight_control"]
                        derived["driver_preflight_total"]=sum(drv[f"window_preflight_p{x}"] for x in range(3))
                        derived["window_blocked_us"]=drv["window_blocked_us"]
                        if "retries" not in row:errors.append("missing_reliability_wcp_retries")
                        else:derived["wcp_retries"]=row["retries"]
                        if "owner_steps" in row:derived["owner_steps"]=row["owner_steps"]
                        derived["terminal_feedback_suspected_full_sent"]=rel["retry_multi_full_sent"]
                        derived["feedback_grace_applied"]=rel["feedback_grace_applied"]
                        derived["feedback_grace_ms_total"]=rel["feedback_grace_ms_total"]
                        derived["wake_coalesced"]=row.get("wake_coalesced",0)
                        derived["wake_marker_full"]=row.get("wake_marker_full",0)
                        if not (cfg[0]==8 and cfg[1]) and rel["feedback_grace_applied"]:
                            errors.append("unexpected_grace_in_baseline")
                        ratios=(("feedback_ack_nack_avg_wait_ms",rel["feedback_ack_wait_ms_total"],rel["feedback_ack_sent"]),
                                ("feedback_window_avg_wait_ms",rel["feedback_window_wait_ms_total"],rel["feedback_window_sent"]),
                                ("rtt_avg_ms",rel["rtt_sample_ms_total"],rel["rtt_samples"]),
                                ("rto_sample_avg_ms",rel["rto_sample_ms_total"],rel["rtt_samples"]),
                                ("retry_avg_late_ms",rel["retry_late_ms_total"],rel["retry_single"]+rel["retry_multi"]),
                                ("retry_base_rto_avg_ms",rel["retry_rto_ms_total"],rel["retry_single"]+rel["retry_multi"]),
                                ("callback_avg_gap_us",drv["callback_gap_us_total"],drv["callback_gap_samples"]),
                                ("rx_queue_avg_delay_us",drv["rx_queue_us_total"],drv["rx_queue_samples"]))
                        for name,total,count in ratios:
                            if count:derived[name]=total/count
                        known=drv["cb_rate6"]+drv["cb_rate24"]+drv["cb_rate_other"]
                        if known:derived["callback_known_24_pct"]=100*drv["cb_rate24"]/known
                        if drv["cb_rate6"] or drv["cb_rate_other"] or drv["cb_fail6"] or drv["cb_fail_other"]:
                            errors.append("reliability_non24_callback")
                        if window in ("drained","provider") and row.get("tx",0)>0 and not drv["cb_rate24"]:
                            errors.append("reliability_callback_rate_unverified")
                        # A legacy phase may still experience raw busy, but
                        # must not execute the candidate preflight path.
                        if not (cfg[1] and cfg[0] in (9,13,14)) and (derived["wcp_preflight_total"] or derived["driver_preflight_total"]):
                            errors.append("unexpected_preflight_in_baseline")
                        for k,v in derived.items():
                            emit("derived",cfg,role,pair,window+"."+k,[v])
                            window_pairs[cfg[0],cfg[2],pair,role,window,k][cfg[1]]=v
                if is_adaptive:
                    af=adaptive_feedback[role].get((i,window))
                    if not af:errors.append("missing_adaptive_feedback_window")
                    else:
                        for k,v in af.items():
                            if k not in ("role","phase","which"):
                                emit("adaptive_feedback",cfg,role,pair,window+"."+k,[v])
                                window_pairs[cfg[0],cfg[2],pair,role,window,k][cfg[1]]=v
                        if not (cfg[1] and cfg[0] in (13,14)) and any(af[k] for k in ("credit_wait_armed","credit_wait_suppressed","credit_wait_released","credit_wake_markers_skipped")):
                            errors.append("unexpected_credit_wait_in_baseline")
                        if not (cfg[1] and cfg[0] in (12,14)) and any(af[k] for k in ("feedback_priority_overtakes","feedback_priority_fairness")):
                            errors.append("unexpected_feedback_priority_in_baseline")
                        if not (cfg[1] and cfg[0] in (11,14)) and any(af[k] for k in ("multi_probe_sent","multi_probe_deferred","multi_probe_feedback")):
                            errors.append("unexpected_multi_probe_in_baseline")
                        if af["feedback_observed"]:
                            emit("derived",cfg,role,pair,window+".feedback_dispatch_avg_us",
                                 [af["feedback_dispatch_us_total"]/af["feedback_observed"]])
                    for k,cls in enumerate(("2_3","4_6","7_plus")):
                        rr=adaptive_rto[role].get((i,window,k))
                        if not rr:
                            errors.append("missing_adaptive_rto_class")
                            continue
                        for key,val in rr.items():
                            if key not in ("role","phase","which","class_index"):
                                metric=f"{window}.class{cls}.{key}"
                                emit("adaptive_rto",cfg,role,pair,metric,[val])
                                window_pairs[cfg[0],cfg[2],pair,role,window,f"class{cls}.{key}"][cfg[1]]=val
                        if rr["rtt_samples"]:
                            emit("derived",cfg,role,pair,f"{window}.class{cls}.rtt_avg_ms",
                                 [rr["rtt_ms_total"]/rr["rtt_samples"]])
                            emit("derived",cfg,role,pair,f"{window}.class{cls}.rto_sample_avg_ms",
                                 [rr["rto_ms_total"]/rr["rtt_samples"]])
                for (idx,w,typ),rt in types[role].items():
                    if idx==i and w==window:
                        emit("type",cfg,role,pair,window+f".type{typ}.tx",[rt["tx"]])
                        emit("type",cfg,role,pair,window+f".type{typ}.rx",[rt["rx"]])
                trace_tx=sum(v["tx"] for (idx,w,_),v in types[role].items() if idx==i and w==window)
                trace_rx=sum(v["rx"] for (idx,w,_),v in types[role].items() if idx==i and w==window)
                emit("reconcile",cfg,role,pair,window+".trace_tx_minus_total",[trace_tx-row.get("tx",trace_tx)])
                emit("reconcile",cfg,role,pair,window+".trace_rx_minus_total",[trace_rx-row.get("rx",trace_rx)])
                if window in ("complete","drained","provider") and successful:
                    emit("window",cfg,role,pair,window+".tx_per_successful_operation",[row["tx"]/len(successful)])
                if role==1 and window=="complete" and row["us"]:
                    data_bytes=sum(r["bytes"] for r in successful if r["op"]!=1)
                    emit("window",cfg,role,pair,"complete.mixed_payload_KiB_s",
                         [data_bytes*1e6/(1024*row["us"])])
                if role==1 and window=="drained" and (
                    row.get("tx_free_end")!=24 or row.get("rx_free_end")!=2 or
                    row.get("large_free_end")!=4 or any(row.get(k)!=0 for k in
                        ("control_end","p0_end","p1_end","p2_end"))):
                    errors.append("requester_bounded_drain_not_empty")
    for (cfg,op),rows in grouped.items():
        good=[r for r in rows if not r["status"]]
        emit("pooled",cfg,1,"all",OPS[op]+".latency_us",[r["us"] for r in good],len(rows),len(rows)-len(good))
        if rows:emit("pooled",cfg,1,"all",OPS[op]+".success_rate_pct",[100*len(good)/len(rows)],len(rows),len(rows)-len(good))
        if op!=1 and sum(r["us"] for r in good):
            emit("pooled",cfg,1,"all",OPS[op]+".service_payload_KiB_s",
                 [sum(r["bytes"] for r in good)*1e6/(1024*sum(r["us"] for r in good))],len(rows),len(rows)-len(good))
        if op==3:
            for k in ("rounds","code_frames"):
                emit("pooled",cfg,1,"all",OPS[op]+"."+k,[r[k] for r in good],len(rows),len(rows)-len(good))
    for (feature,mixed,pair,op),vals in pair_values.items():
        if set(vals)=={0,1}:
            emit("paired_p95_delta",(feature,1,mixed),1,pair,OPS[op]+".candidate_minus_baseline_us",
                 [vals[1][0]-vals[0][0]])
            emit("paired_p99_delta",(feature,1,mixed),1,pair,OPS[op]+".candidate_minus_baseline_us",
                 [vals[1][1]-vals[0][1]])
    for (feature,mixed,pair,role,window,k),vals in window_pairs.items():
        if set(vals)=={0,1}:
            emit("paired_window_delta",(feature,1,mixed),role,pair,window+"."+k+".candidate_minus_baseline",
                 [vals[1]-vals[0]])
    for role,(_,rows) in by_role.items():
        for event in rows["recovery"]:
            emit("note",(0,0,0),role,"all","post_export_watchdog_split_recovered",[event["count"]])
    return outputs,anon,errors


def self_test():
    assert summary([1,2,3,4,5])==[3,3,5,5,5,15]
    start="will_wcp_v1,start,role=1,phases=1,samples=50,pairs=3,features=2"
    fail="will_wcp_v1,result,role=1,pass=0,reason=-10,phases=0,failures=1,overflow=0,ops=0"
    assert "firmware_result_fail" in parse(start+"\n"+fail)[2]
    assert parse("will_wcp_v1,FAIL,allocate")[2]
    suffix="role=1,phase=45,op=1,seq=36,status=0,us=20800,bytes=4,rounds=1,code_frames=0"
    split="will_wcp_v1,op,E (361030) task_wdt: Task watchdog got triggered. Test\nE (361030) task_wdt: - IDLE\n"+suffix
    restored,count=recover_watchdog_split(split)
    assert count==1 and restored==["will_wcp_v1,op,"+suffix]
    assert recover_watchdog_split(split.replace("us=20800,", ""))[1]==0
    # Complete four-cell paired fixture (one feature, both mixed/clean,
    # both policies), synthetic rows only. This tests phase/seq/role matching.
    logs={1:["will_wcp_v1,start,role=1,phases=4,samples=1,pairs=1,features=1"],
          2:["will_wcp_v1,start,role=2,phases=4,samples=1,pairs=1,features=1"]}
    for i in range(4):
        candidate=i%2;mixed=i//2
        counts={1:1,2:1 if mixed else 10,3:1 if mixed else 5}
        requests=counts[1]+counts[2]+9*counts[3]
        for role in (1,2):
            logs[role].append(f"will_wcp_v1,phase,role={role},phase={i},feature=1,candidate={candidate},mixed={mixed},pair=0,"
                              f"p0={counts[1] if role==1 else 0},page={counts[2] if role==1 else 0},code={counts[3] if role==1 else 0},"
                              f"failures=0,provider_requests={requests if role==2 else 0},provider_responses={requests if role==2 else 0}")
            for window in (("idle","complete","drained") if role==1 else ("idle","provider")):
                logs[role].append(f"will_wcp_v1,window,role={role},phase={i},which={window},us=10000,tx=0,rx=0,"
                                  "tx_free_end=24,rx_free_end=2,large_free_end=4,control_end=0,p0_end=0,p1_end=0,p2_end=0")
        for op,n in counts.items():
            for j in range(n):
                logs[1].append(f"will_wcp_v1,op,role=1,phase={i},op={op},seq={j},status=0,us=100,bytes={4 if op==1 else 4096 if op==2 else 65536},rounds={1 if op!=3 else 9},code_frames={0 if op!=3 else 49}")
    for role in (1,2):
        ops=sum(",op," in line for line in logs[role])
        logs[role].append(f"will_wcp_v1,result,role={role},pass=1,reason=0,phases=4,failures=0,overflow=0,ops={ops}")
    rows,anon,errs=aggregate([parse("\n".join(logs[r])) for r in (1,2)])
    assert rows and anon and not errs, errs
    for feature in (5,6,7):
        phy_logs={}
        for role,lines in logs.items():
            converted=[]
            for line in lines:
                if ",phase," in line:
                    cand=int(re.search(r"candidate=(\d+)",line).group(1))
                    line=line.replace("feature=1",f"feature={feature}")
                    line+=f",selected_phy={feature-4 if cand else 0},frame_limit=1470,stride=1438,single=1442,max_message=8192,compact=1,secure=1,boundary_retries=0"
                if ",window," in line:
                    line+=","+",".join(k+"=0" for k in PHY_WINDOW)
                converted.append(line)
            phy_logs[role]="\n".join(converted)
        good=aggregate([parse(phy_logs[r]) for r in (1,2)])
        assert good[0] and not good[2],good[2]
        wrong=phy_logs[1].replace("pending_end=0","pending_end=1")
        assert "phy_boundary_sdk_pending" in aggregate([parse(wrong),parse(phy_logs[2])])[2]
    # Wrong or missing negotiated/config mode must not validate a PHY result.
    missing=phy_logs[1].replace("selected_phy=3,","")
    assert "missing_phy_phase_fields" in aggregate([parse(missing),parse(phy_logs[2])])[2]
    # Reliability fixtures use fixed-data PHY for baseline and candidate, with
    # a validated startup audit and separate RTO vs lane-preflight fields.
    for feature in (8,9,10):
        rel_logs={}
        for role,lines in logs.items():
            converted=[f"will_wcp_v1,setup,role={role},control_phy=2,data_phy=3,control_window=2,data_window=4,initial_phy=2"]
            for line in lines:
                if ",phase," in line:
                    cand=int(re.search(r"candidate=(\d+)",line).group(1))
                    line=line.replace("feature=1",f"feature={feature}")
                    line+=f",selected_phy=2,frame_limit=1470,stride=1438,single=1442,max_message=8192,compact=1,secure=1,boundary_retries=0,feedback_grace_ms={20 if cand and feature==8 else 0},lane_preflight={int(cand and feature==9)},coalesced_wake={int(cand and feature==10)}"
                if ",window," in line:
                    line+=",retries=0,"+",".join(k+"=0" for k in PHY_WINDOW)
                    phase=int(re.search(r"phase=(\d+)",line).group(1));which=re.search(r"which=(\w+)",line).group(1)
                    converted.append(f"will_wcp_v1,reliability,role={role},phase={phase},which={which},"+",".join(k+"=0" for k in RELIABILITY))
                    converted.append(f"will_wcp_v1,reliability_driver,role={role},phase={phase},which={which},"+",".join(k+"=0" for k in RELIABILITY_DRIVER))
                converted.append(line)
            rel_logs[role]="\n".join(converted)
        good=aggregate([parse(rel_logs[r]) for r in (1,2)])
        assert good[0] and not good[2],good[2]
        wrong=rel_logs[1].replace("initial_phy=2","initial_phy=0")
        assert "reliability_startup_phy_audit_missing_or_wrong" in aggregate([parse(wrong),parse(rel_logs[2])])[2]
        wrong=rel_logs[1].replace("cb_rate6=0","cb_rate6=1")
        assert "reliability_non24_callback" in aggregate([parse(wrong),parse(rel_logs[2])])[2]
    for feature in (11,12,13,14):
        adaptive_logs={}
        for role,text in rel_logs.items():
            converted=[]
            for line in text.splitlines():
                if ",phase," in line:
                    cand=int(re.search(r"candidate=(\d+)",line).group(1))
                    line=line.replace("feature=10",f"feature={feature}").replace("coalesced_wake=1","coalesced_wake=0")
                    line+=f",multi_rto={int(cand and feature in (11,14))},feedback_priority={int(cand and feature in (12,14))},credit_wait={int(cand and feature in (13,14))},warmup_ops={2 if role==1 else 0},warmup_rounds={10 if role==1 else 0},warmup_requests={10 if role==2 else 0},warmup_responses={10 if role==2 else 0}"
                if ",window," in line:
                    phase=int(re.search(r"phase=(\d+)",line).group(1));which=re.search(r"which=(\w+)",line).group(1)
                    converted.append(f"will_wcp_v1,adaptive_feedback,role={role},phase={phase},which={which},"+",".join(k+"=0" for k in ADAPTIVE_FEEDBACK))
                    for k in range(3):
                        converted.append(f"will_wcp_v1,adaptive_rto,role={role},phase={phase},which={which},class_index={k},"+",".join(name+"=0" for name in ADAPTIVE_RTO if name!="class_index"))
                converted.append(line)
            result=next(l for l in converted if ",result," in l)
            ops=re.search(r"ops=(\d+)",result).group(1)
            converted.append(f"will_wcp_v1,export_done,role={role},phases=4,ops={ops},version=1")
            adaptive_logs[role]="\n".join(converted)
        good=aggregate([parse(adaptive_logs[r]) for r in (1,2)])
        assert good[0] and not good[2],good[2]
        missing="\n".join(l for l in adaptive_logs[1].splitlines() if ",export_done," not in l)
        assert "missing_or_duplicate_export_done" in aggregate([parse(missing),parse(adaptive_logs[2])])[2]
        wrong=adaptive_logs[1].replace("warmup_rounds=10","warmup_rounds=9")
        assert "adaptive_warmup_counts_mismatch" in aggregate([parse(wrong),parse(adaptive_logs[2])])[2]
        late=adaptive_logs[1].replace("credit_wait_armed=0","credit_wait_armed=1")
        assert "unexpected_credit_wait_in_baseline" in aggregate([parse(late),parse(adaptive_logs[2])])[2]
    print("PASS: legacy/PHY/reliability/adaptive paired fixtures, watchdog recovery, mode/callback/pending and export-tail validation")


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("logs",nargs="*")
    p.add_argument("--operations",type=Path,help="optional anonymous per-operation numeric CSV")
    p.add_argument("--self-test",action="store_true")
    a=p.parse_args()
    if a.self_test:self_test();return
    if len(a.logs)!=2:p.error("provide two role logs")
    outputs,anon,errors=aggregate([parse(Path(path).read_text(encoding="utf-8",errors="replace")) for path in a.logs])
    w=csv.writer(sys.stdout,lineterminator="\n")
    w.writerow(HEADER);w.writerows(outputs)
    for issue in sorted(set(errors)):
        w.writerow(["validation","","","","","",issue,errors.count(issue)])
    w.writerow(["validation","","","","","","pass",int(not errors)])
    if a.operations:
        with a.operations.open("w",encoding="utf-8",newline="") as fp:
            out=csv.writer(fp,lineterminator="\n")
            out.writerow(["feature","candidate","mixed","pair","phase","op","seq","status","us","bytes","rounds","code_frames"])
            out.writerows(anon)
    if errors:raise SystemExit(1)


if __name__=="__main__":main()
