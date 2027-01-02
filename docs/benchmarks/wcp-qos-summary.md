# QoS benchmark: complete validated cohorts

Each cell is baseline / candidate for the same run. n = measured batches per arm; pages = successful 4 KiB transfers. Local_max = max of target-device acquired_us within each batch, a lower bound on distributed wall time; its equivalent KiB/s is an upper-bound rate estimate, NOT RF throughput. Host wall is runner-observed batch time. P95 is nearest rank. Preparation transfers and trace probes are excluded. Counters before/after settling include maintenance + feedback, not MAC air-frame counts. SDK BUSY and MAC failures are separate; raw SDK submissions/air airtime are not available. Jain = equality of direction-specific local rates, not RF fairness. CPU = time-weighted snapshot intervals, including settle, not application-only CPU. RAM lifetime minima are cumulative across preceding arms, not isolated per-mode overhead. ABBA counts only complete role-matched blocks; unmatched and odd tails stay in full arm summaries but are omitted from block win comparison.

## screen-ab: 3 nodes, modes 16 / 112, FAIL

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| single | 25/25; 25/25 | 44.18/47.82 | 42.20/44.88 | 71.65/76.94 | 40.75/68.20 : 44.43/73.53 | 90.54/83.65 | 74.35/69.59 | 1/3 (1/0) |
| bidi | 25/25; 100/100 | 103.68/99.12 | 96.52/96.16 | 147.00/137.76 | 70.38/126.48 : 64.94/122.29 | 154.31/161.42 | 134.89/140.71 | 2/3 (1/0) |
| triangle | 25/25; 150/150 | 135.50/117.94 | 125.80/115.17 | 197.29/155.96 | 88.03/142.59 : 81.01/129.19 | 177.12/203.50 | 156.62/174.75 | 2/3 (1/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| single | 204/240 : 218/248 | 1/0 : 7/6 | 0/0 : 0/0 | 21/21 : 24/24 | 0/0 : 0/0 | -/-/- : -/-/- | 0.998/0.951 | 2/2 matched & disjoint |
| bidi | 848/935 : 828/924 | 66/29 : 62/14 | 0/0 : 0/0 | 46/46 : 45/45 | 0/0 : 0/0 | -/-/- : -/-/- | 0.973/0.966 | 2/2 matched & disjoint |
| triangle | 1495/1633 : 1407/1534 | 122/52 : 88/53 | 0/0 : 0/0 | 132/132 : 135/135 | 0/0 : 0/0 | -/-/- : -/-/- | 0.991/0.999 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| single | 35.2/29.1/30.1 : 34.8/35.7/34.0 | 72111/790792 : 72195/790792 | 33524/785612 : 33524/785612 | 6/6 | 0/0 |
| bidi | 60.6/57.5/16.2 : 66.5/64.6/16.9 | 72195/790792 : 72195/790792 | 33344/785612 : 33344/785612 | 6/6 | 0/0 |
| triangle | 56.3/55.1/55.5 : 62.5/60.8/62.4 | 72463/790792 : 68887/790792 | 33344/785612 : 33344/785612 | 6/6 | 0/0 |

## screen-headroom: 3 nodes, modes 80 / 112, SMOKE_PASS

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 30/30; 180/180 | 163.50/165.64 | 160.76/167.15 | 208.08/228.29 | 117.69/176.68 : 122.78/193.56 | 146.79/144.89 | 132.99/130.80 | 1/3 (0/0) |
| triangle | 30/30; 180/180 | 128.21/115.20 | 126.34/109.39 | 170.77/162.59 | 87.52/144.36 : 79.05/130.40 | 187.20/208.34 | 166.27/180.61 | 3/3 (0/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 2533/2698 : 2539/2704 | 149/38 : 156/50 | 0/0 : 0/0 | 160/159 : 163/161 | 0/0 : 0/0 | 67.54/85.50/71.17 : 69.24/88.71/92.05 | 0.998/1.000 | 2/2 matched & disjoint |
| triangle | 1772/1975 : 1776/1964 | 109/47 : 96/37 | 0/0 : 0/0 | 165/165 : 164/164 | 0/0 : 0/0 | -/-/- : -/-/- | 0.999/0.999 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| mixed | 61.0/61.0/59.3 : 60.3/59.2/57.9 | 72451/790792 : 72111/790792 | 33116/785612 : 33116/785612 | 6/6 | 0/0 |
| triangle | 27.3/26.6/26.2 : 32.1/31.9/31.5 | 72111/790792 : 72111/790792 | 33116/785612 : 33116/785612 | 6/6 | 60/39 |

## screen-mixed: 3 nodes, modes 16 / 112, SMOKE_PASS

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 30/30; 180/180 | 171.38/181.50 | 162.79/172.84 | 277.65/268.01 | 122.61/205.20 : 129.41/200.62 | 140.04/132.23 | 127.95/120.78 | 1/3 (0/0) |
| triangle | 30/30; 180/180 | 120.80/131.83 | 120.43/115.85 | 159.55/184.23 | 79.10/132.55 : 88.51/162.62 | 198.67/182.05 | 174.18/160.57 | 0/3 (0/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 2576/2748 : 2597/2772 | 198/83 : 208/73 | 0/0 : 0/0 | 147/143 : 165/163 | 0/0 : 0/0 | 78.73/90.69/109.35 : 70.17/84.74/86.45 | 0.998/0.994 | 2/2 matched & disjoint |
| triangle | 1697/1855 : 1841/2000 | 84/25 : 125/32 | 0/0 : 0/0 | 161/161 : 157/157 | 0/0 : 0/0 | -/-/- : -/-/- | 0.999/0.996 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| mixed | 41.3/41.9/41.3 : 56.6/56.3/57.2 | 72195/790792 : 72111/790792 | 33116/785612 : 33116/785612 | 6/6 | 0/0 |
| triangle | 56.4/55.1/56.5 : 54.6/52.8/53.6 | 72111/790792 : 72111/790792 | 33116/785612 : 33116/785612 | 6/6 | 0/0 |

## screen-owner: 3 nodes, modes 80 / 336, FAIL

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 25/25; 150/150 | 162.96/162.58 | 165.39/148.35 | 209.61/210.68 | 120.91/186.96 : 117.88/194.89 | 147.27/147.62 | 132.51/134.89 | 1/3 (1/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 2147/2300 : 2173/2306 | 149/51 : 139/42 | 0/0 : 0/0 | 132/131 : 132/130 | 0/0 : 0/0 | 77.58/88.39/71.95 : 61.34/103.39/88.77 | 0.998/0.995 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| mixed | 65.0/41.2/62.4 : 65.5/63.3/62.0 | 72111/790792 : 72111/790792 | 33116/781908 : 33116/781908 | 6/6 | 0/0 |

## screen-reclaim: 3 nodes, modes 80 / 208, SMOKE_PASS

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 30/30; 180/180 | 163.55/164.84 | 162.11/162.88 | 213.46/224.39 | 116.64/184.62 : 110.97/185.34 | 146.74/145.60 | 133.36/130.28 | 1/3 (0/0) |
| triangle | 30/30; 180/180 | 133.20/129.80 | 127.84/123.21 | 195.37/189.94 | 91.42/155.20 : 76.74/153.27 | 180.18/184.90 | 159.29/163.62 | 2/3 (0/0) |
| fanin | 30/30; 60/60 | 54.16/54.96 | 49.87/54.46 | 75.31/76.56 | 45.35/69.83 : 43.45/65.03 | 147.71/145.56 | 117.61/116.29 | 1/3 (0/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 2595/2770 : 2575/2741 | 153/45 : 158/43 | 0/0 : 0/0 | 163/162 : 102/101 | 0/0 : 60/60 | 66.92/71.39/78.80 : 71.89/88.40/87.66 | 0.997/0.994 | 2/2 matched & disjoint |
| triangle | 1722/1889 : 1767/1930 | 112/62 : 96/50 | 0/0 : 0/0 | 163/163 : 67/67 | 0/0 : 102/102 | -/-/- : -/-/- | 0.999/0.994 | 2/2 matched & disjoint |
| fanin | 503/567 : 512/587 | 18/13 : 7/3 | 0/0 : 0/0 | 53/53 : 44/44 | 0/0 : 15/15 | -/-/- : -/-/- | 0.993/0.979 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| mixed | 43.4/42.1/43.1 : 60.7/59.8/60.3 | 72183/790792 : 72183/790792 | 33116/785612 : 33116/785612 | 6/6 | 0/0 |
| triangle | 57.3/52.5/56.1 : 55.1/53.6/55.2 | 70887/790792 : 72183/790792 | 33116/785612 : 33116/785612 | 6/6 | 0/0 |
| fanin | 43.8/41.9/42.7 : 45.5/45.5/45.9 | 67399/790792 : 72111/790792 | 33116/781908 : 33116/781908 | 6/6 | 0/0 |

## smoke3: 3 nodes, modes 0 / 496, SMOKE_PASS

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| single | 2/2; 2/2 | 30.33/41.42 | 28.48/22.50 | 32.18/60.35 | 26.84/29.02 : 38.09/56.85 | 131.88/96.56 | 100.39/78.00 | 0/1 (0/0) |
| fixed | 2/2; 2/2 | 54.19/33.68 | 37.08/20.11 | 71.29/47.25 | 50.44/67.37 : 30.36/44.08 | 73.82/118.78 | 61.33/89.89 | 1/1 (0/0) |
| fixed2 | 2/2; 4/4 | 60.59/86.45 | 47.73/81.67 | 73.45/91.23 | 39.57/70.15 : 68.16/87.77 | 132.03/92.53 | 109.41/78.98 | 0/1 (0/0) |
| bidi | 2/2; 8/8 | 62.58/76.73 | 56.03/63.83 | 69.14/89.64 | 45.45/65.27 : 57.33/86.23 | 255.67/208.51 | 197.14/167.72 | 0/1 (0/0) |
| triangle | 2/2; 12/12 | 136.29/106.87 | 110.69/98.75 | 161.88/114.98 | 76.34/155.85 : 64.28/111.02 | 176.10/224.58 | 155.94/187.71 | 1/1 (0/0) |
| fanout | 2/2; 8/8 | 135.13/123.58 | 123.88/121.11 | 146.38/126.05 | 84.61/143.16 : 65.46/122.47 | 118.40/129.47 | 107.38/116.96 | 1/1 (0/0) |
| fanin | 2/2; 4/4 | 61.18/47.38 | 47.27/28.22 | 75.10/66.53 | 53.81/68.75 : 37.00/62.42 | 130.76/168.86 | 106.73/131.88 | 1/1 (0/0) |
| mixed | 2/2; 12/12 | 191.12/140.66 | 140.31/107.42 | 241.93/173.89 | 132.31/238.60 : 84.03/169.81 | 125.57/170.63 | 117.93/142.84 | 1/1 (0/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| single | 13/16 : 13/16 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 0.993/0.805 | 2/2 matched & disjoint |
| fixed | 17/21 : 13/16 | 1/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 0.899/0.831 | 2/2 matched & disjoint |
| fixed2 | 26/30 : 28/33 | 1/0 : 2/0 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 0.976/0.981 | 2/2 matched & disjoint |
| bidi | 52/60 : 64/68 | 1/0 : 6/3 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 1.000/1.000 | 2/2 matched & disjoint |
| triangle | 102/116 : 112/124 | 16/12 : 9/5 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 3/3 | -/-/- : -/-/- | 0.989/0.991 | 2/2 matched & disjoint |
| fanout | 63/71 : 68/76 | 5/0 : 2/0 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 5/5 | -/-/- : -/-/- | 0.929/0.964 | 2/2 matched & disjoint |
| fanin | 31/35 : 31/36 | 3/2 : 1/0 | 0/0 : 0/0 | 0/0 : 1/1 | 0/0 : 1/1 | -/-/- : -/-/- | 0.940/0.851 | 2/2 matched & disjoint |
| mixed | 174/187 : 169/180 | 23/9 : 19/9 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 1/1 | 117.65/135.34/90.91 : 51.02/70.91/84.17 | 0.978/0.984 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| single | 36.0/48.3/40.7 : 23.7/33.7/26.5 | 72463/790792 : 72463/790792 | 35380/785612 : 35380/785612 | 2/1 | 0/0 |
| fixed | 44.4/41.0/18.6 : 45.8/45.9/20.0 | 72463/790792 : 72463/790792 | 35088/785612 : 35088/785612 | 2/2 | 0/0 |
| fixed2 | 56.3/52.6/17.3 : 43.1/47.9/15.3 | 72463/790792 : 72463/790792 | 35088/785612 : 35088/785612 | 3/3 | 0/0 |
| bidi | 80.7/80.5/17.3 : 76.7/76.9/15.1 | 72463/790792 : 72463/790792 | 35088/785612 : 35088/785612 | 3/2 | 0/0 |
| triangle | 61.0/52.4/59.0 : 52.0/56.3/57.2 | 72463/790792 : 72463/790792 | 33524/785612 : 33524/785612 | 4/4 | 0/0 |
| fanout | 44.7/45.2/39.2 : 44.6/42.1/44.7 | 72195/790792 : 72463/790792 | 33524/785612 : 33524/785612 | 6/5 | 0/0 |
| fanin | 37.1/34.4/28.8 : 51.1/59.9/44.1 | 71927/790792 : 72463/790792 | 33524/785612 : 33524/785612 | 6/6 | 0/0 |
| mixed | 52.4/52.8/56.8 : 60.1/58.3/63.0 | 72463/790792 : 72463/790792 | 33524/785612 : 33524/785612 | 5/5 | 0/0 |

## final-2node: 2 nodes, modes 0 / 80, FAIL

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| fixed | 50/50; 50/50 | 31.89/29.69 | 26.07/25.97 | 62.44/58.19 | 28.61/59.47 : 26.40/54.78 | 125.41/134.71 | 96.71/102.03 | 2/3 (0/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| fixed | 359/352 : 373/357 | 20/13 : 24/18 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 0.975/0.998 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| fixed | 41.0/40.6 : 25.0/41.6 | 72331/790792 : 72331/790792 | 33836/785612 : 33836/785612 | 1/1 | 0/0 |

## final-2node-remain: 2 nodes, modes 0 / 80, SMOKE_PASS

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| fixed2 | 50/50; 100/100 | 67.08/64.34 | 58.90/61.53 | 105.92/98.23 | 48.28/92.04 : 46.83/83.04 | 119.27/124.33 | 99.41/102.85 | 1/3 (0/0) |
| bidi | 50/50; 200/200 | 79.20/71.94 | 75.42/68.48 | 109.36/97.46 | 54.44/91.28 : 49.70/84.47 | 202.02/222.41 | 165.97/181.35 | 3/3 (0/0) |
| bidi_mixed | 50/50; 200/200 | 114.53/115.50 | 112.39/110.78 | 163.67/158.25 | 83.70/138.88 : 85.14/138.08 | 139.70/138.53 | 119.81/120.26 | 1/3 (0/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| fixed2 | 740/730 : 713/703 | 59/28 : 46/20 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 0.998/1.000 | 2/2 matched & disjoint |
| bidi | 1413/1394 : 1386/1364 | 65/10 : 49/12 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 1.000/1.000 | 2/2 matched & disjoint |
| bidi_mixed | 2258/2235 : 2223/2202 | 81/18 : 82/12 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | 56.52/73.61/87.61 : 56.41/71.85/85.86 | 0.999/0.999 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| fixed2 | 47.0/45.1 : 51.5/50.3 | 72063/790792 : 72331/790792 | 33836/785612 : 33836/785612 | 2/2 | 0/0 |
| bidi | 64.1/63.2 : 64.8/64.3 | 72331/790792 : 72331/790792 | 33836/785612 : 33836/785612 | 2/2 | 0/0 |
| bidi_mixed | 66.1/65.6 : 66.4/66.0 | 72331/790792 : 72331/790792 | 33772/785612 : 33772/785612 | 2/2 | 0/0 |

## final-3node: 3 nodes, modes 0 / 80, SMOKE_PASS

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| fixed | 50/50; 50/50 | 35.10/33.30 | 28.43/28.30 | 72.79/58.48 | 31.63/69.37 : 29.80/55.19 | 113.95/120.11 | 89.42/92.88 | 2/3 (0/0) |
| fixed2 | 50/50; 100/100 | 60.53/63.14 | 55.55/57.26 | 102.51/93.87 | 43.05/82.19 : 45.73/83.12 | 132.17/126.70 | 108.04/104.04 | 0/3 (0/0) |
| bidi | 50/50; 200/200 | 86.19/87.01 | 78.73/83.49 | 121.13/128.80 | 57.98/104.10 : 59.67/99.10 | 185.65/183.89 | 151.48/150.66 | 1/3 (0/0) |
| bidi_mixed | 50/50; 200/200 | 118.59/113.71 | 111.86/108.78 | 173.13/171.31 | 85.31/138.88 : 83.38/137.98 | 134.91/140.71 | 117.72/120.72 | 2/3 (0/0) |
| single | 50/50; 50/50 | 88.45/47.21 | 121.03/42.80 | 152.72/82.31 | 85.04/148.70 : 43.72/78.94 | 45.22/84.73 | 40.80/70.22 | 3/3 (0/0) |
| triangle | 50/50; 300/300 | 190.17/121.34 | 183.83/123.31 | 252.93/161.15 | 144.93/219.65 : 81.36/133.37 | 126.20/197.80 | 115.71/174.63 | 3/3 (0/0) |
| fanin | 50/50; 100/100 | 135.11/58.98 | 132.48/55.54 | 182.03/91.04 | 124.75/155.46 : 51.25/80.59 | 59.21/135.63 | 53.67/109.65 | 3/3 (0/0) |
| fanout | 50/50; 200/200 | 202.84/147.09 | 220.74/148.90 | 269.72/182.04 | 143.09/229.69 : 85.97/157.86 | 78.88/108.78 | 73.86/99.26 | 3/3 (0/0) |
| mixed | 50/50; 300/300 | 192.55/152.65 | 190.25/150.28 | 230.71/192.31 | 152.39/212.45 : 110.40/173.88 | 124.64/157.22 | 114.99/141.79 | 3/3 (0/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| fixed | 336/391 : 331/420 | 6/2 : 5/3 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 0.999/0.998 | 2/2 matched & disjoint |
| fixed2 | 697/804 : 712/816 | 34/15 : 37/11 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 1.000/1.000 | 2/2 matched & disjoint |
| bidi | 1648/1819 : 1676/1847 | 204/104 : 242/133 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 0.999/1.000 | 2/2 matched & disjoint |
| bidi_mixed | 2272/2479 : 2230/2431 | 110/28 : 75/10 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | 69.16/70.99/90.11 : 52.78/60.53/87.96 | 1.000/1.000 | 2/2 matched & disjoint |
| single | 411/480 : 434/527 | 11/3 : 14/6 | 0/0 : 0/0 | 0/0 : 34/34 | 0/0 : 0/0 | -/-/- : -/-/- | 0.968/1.000 | 2/2 matched & disjoint |
| triangle | 2912/3196 : 2846/3115 | 192/89 : 166/59 | 0/0 : 0/0 | 0/0 : 255/255 | 0/0 : 0/0 | -/-/- : -/-/- | 0.999/0.999 | 2/2 matched & disjoint |
| fanin | 879/999 : 906/1005 | 32/22 : 46/27 | 0/0 : 0/0 | 0/0 : 91/91 | 0/0 : 0/0 | -/-/- : -/-/- | 0.998/0.999 | 2/2 matched & disjoint |
| fanout | 1946/2156 : 2021/2225 | 129/48 : 146/59 | 0/0 : 0/0 | 0/0 : 180/180 | 0/0 : 0/0 | -/-/- : -/-/- | 0.980/0.985 | 2/2 matched & disjoint |
| mixed | 4091/4400 : 4065/4332 | 208/33 : 193/50 | 0/0 : 0/0 | 0/0 : 250/250 | 0/0 : 0/0 | 66.52/84.52/89.82 : 53.97/60.80/81.01 | 1.000/1.000 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| fixed | 41.8/40.5/18.8 : 42.9/23.6/12.2 | 72063/790792 : 71879/790792 | 34980/785612 : 34980/785612 | 1/1 | 0/0 |
| fixed2 | 52.4/52.0/18.2 : 50.5/49.2/17.2 | 71879/790792 : 72063/790792 | 33588/785612 : 33588/785612 | 2/2 | 0/0 |
| bidi | 64.6/64.0/16.8 : 65.7/64.9/16.3 | 67363/790792 : 70851/790792 | 33296/785612 : 33296/785612 | 2/2 | 0/0 |
| bidi_mixed | 63.6/62.7/14.9 : 65.4/64.3/15.4 | 72063/790792 : 72147/790792 | 33296/785612 : 33296/785612 | 2/2 | 0/0 |
| single | 24.5/23.3/23.9 : 33.3/20.8/21.1 | 72063/790792 : 72415/790792 | 33296/785612 : 33296/785612 | 6/6 | 0/0 |
| triangle | 47.2/46.4/45.7 : 57.1/56.7/56.4 | 72063/790792 : 72063/790792 | 33296/785612 : 33296/785612 | 6/6 | 0/2 |
| fanin | 26.4/26.1/25.7 : 41.6/41.6/39.1 | 71879/790792 : 71879/790792 | 33296/785612 : 33296/785612 | 6/6 | 0/0 |
| fanout | 36.4/34.5/35.3 : 46.5/44.4/45.6 | 72063/790792 : 72063/790792 | 33116/785612 : 33116/785612 | 6/6 | 0/0 |
| mixed | 57.8/46.6/46.3 : 61.8/60.4/61.0 | 71879/790792 : 72147/790792 | 33116/785612 : 33116/785612 | 6/6 | 0/0 |

## screen-narrow-a2: 3 nodes, modes 80 / 624, SMOKE_PASS

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 30/30; 180/180 | 179.15/177.99 | 182.96/171.89 | 249.35/241.27 | 127.99/200.90 : 125.86/194.96 | 133.96/134.84 | 107.01/123.11 | 2/3 (0/0) |
| bidi_mixed | 30/30; 120/120 | 136.74/137.61 | 131.26/128.73 | 227.68/190.18 | 100.70/173.04 : 101.70/165.48 | 117.01/116.27 | 104.00/104.45 | 2/3 (0/0) |
| triangle | 30/30; 180/180 | 126.55/127.03 | 126.11/123.82 | 174.40/187.19 | 88.52/147.66 : 88.12/148.44 | 189.65/188.94 | 167.25/168.06 | 2/3 (0/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 2568/2749 : 2621/2804 | 212/78 : 235/113 | 0/0 : 0/0 | 149/144 : 168/167 | 0/0 : 0/0 | 65.49/85.10/87.23 : 78.96/79.80/95.59 | 0.998/0.998 | 2/2 matched & disjoint |
| bidi_mixed | 1444/1552 : 1415/1555 | 62/9 : 45/6 | 0/0 : 0/0 | 54/54 : 45/44 | 0/0 : 0/0 | 64.53/70.49/86.89 : 42.82/67.25/80.75 | 0.990/0.997 | 2/2 matched & disjoint |
| triangle | 1658/1822 : 1720/1887 | 99/55 : 124/55 | 0/0 : 0/0 | 166/166 : 167/167 | 0/0 : 0/0 | -/-/- : -/-/- | 0.999/0.997 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| mixed | 53.7/52.6/53.1 : 59.7/59.5/60.9 | 71879/790792 : 72063/790792 | 33296/785612 : 33296/785612 | 6/6 | 0/0 |
| bidi_mixed | 64.8/63.8/14.3 : 43.3/41.7/10.9 | 72147/790792 : 72147/790792 | 33296/785612 : 33296/785612 | 6/6 | 0/0 |
| triangle | 58.0/56.2/56.8 : 60.0/57.9/59.6 | 67095/790792 : 72147/790792 | 33296/785612 : 33296/785612 | 6/6 | 0/0 |

## screen-narrow-r1: 3 nodes, modes 80 / 208, SMOKE_PASS

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 30/30; 180/180 | 188.28/186.22 | 179.81/175.93 | 264.72/276.69 | 133.94/228.09 : 136.17/225.50 | 127.47/128.88 | 117.47/117.86 | 2/3 (0/0) |
| triangle | 30/30; 180/180 | 123.71/121.17 | 121.82/121.15 | 171.03/163.23 | 82.01/138.96 : 80.88/131.24 | 194.01/198.07 | 170.16/172.89 | 2/3 (0/0) |
| fanin | 30/30; 60/60 | 65.33/63.57 | 59.32/54.03 | 99.14/101.47 | 54.47/89.68 : 54.56/88.89 | 122.46/125.84 | 101.11/103.26 | 2/3 (0/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 2548/2705 : 2552/2719 | 156/39 : 168/44 | 0/0 : 0/0 | 140/135 : 162/161 | 0/0 : 0/0 | 95.89/96.61/95.80 : 70.32/81.11/93.41 | 0.994/0.993 | 2/2 matched & disjoint |
| triangle | 1754/1902 : 1696/1859 | 90/46 : 91/34 | 0/0 : 0/0 | 150/150 : 163/163 | 0/0 : 0/0 | -/-/- : -/-/- | 0.997/0.999 | 2/2 matched & disjoint |
| fanin | 534/589 : 526/592 | 31/24 : 26/18 | 0/0 : 0/0 | 55/55 : 59/59 | 0/0 : 0/0 | -/-/- : -/-/- | 0.991/0.986 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| mixed | 58.8/57.9/58.8 : 55.7/55.0/55.4 | 72063/790792 : 72063/790792 | 33296/785612 : 33296/785612 | 6/6 | 0/0 |
| triangle | 56.3/54.6/54.8 : 59.4/56.6/58.9 | 72147/790792 : 72063/790792 | 33296/785612 : 33296/785612 | 6/6 | 0/0 |
| fanin | 41.0/40.3/39.6 : 40.9/40.1/40.2 | 71823/790792 : 71795/790792 | 33296/783760 : 33296/783760 | 6/6 | 0/0 |

## smoke-narrow-run: 3 nodes, modes 0 / 752, SMOKE_PASS

| Workload | n/page A:B | Local mean ms | P50 | P95 | Page mean/P95 A:B | Local KiB/s | Host KiB/s | ABBA candidate wins (tail/unmatched) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 2/2; 12/12 | 176.52/143.09 | 157.97/121.13 | 195.06/165.06 | 108.43/190.77 : 94.04/161.71 | 135.97/167.72 | 117.43/154.10 | 1/1 (0/0) |
| bidi_mixed | 2/2; 8/8 | 140.10/163.90 | 109.15/118.94 | 171.05/208.87 | 104.02/166.85 : 136.91/205.10 | 114.20/97.62 | 103.07/87.94 | 0/1 (0/0) |
| triangle | 2/2; 12/12 | 99.30/130.01 | 70.79/101.47 | 127.81/158.54 | 58.05/124.26 : 73.54/155.19 | 241.69/184.61 | 200.10/167.35 | 0/1 (0/0) |
| fanin | 2/2; 4/4 | 43.99/58.15 | 27.32/47.69 | 60.66/68.61 | 37.32/57.62 : 41.13/62.89 | 181.87/137.57 | 131.46/111.52 | 0/1 (0/0) |
| fanout | 2/2; 8/8 | 125.22/132.01 | 123.92/122.50 | 126.52/141.52 | 69.82/123.10 : 91.04/137.87 | 127.78/121.20 | 114.40/110.20 | 0/1 (0/0) |
| fixed | 2/2; 2/2 | 48.66/45.16 | 43.41/32.90 | 53.92/57.43 | 45.23/50.30 : 41.56/53.76 | 82.20/88.57 | 69.25/72.68 | 1/1 (0/0) |

| Workload | WCP TX/RX A:B | Retries/long RTO A:B | MAC fail/SDK BUSY A:B | Receipt waits/wakes A:B | Drains/hits A:B | SIGNAL/LOCK/UNLOCK P95 A:B | Jain A:B | Owner boundaries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mixed | 195/199 : 163/173 | 29/11 : 20/9 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | 77.19/77.69/130.45 : 73.99/74.53/60.82 | 0.996/0.986 | 2/2 matched & disjoint |
| bidi_mixed | 89/97 : 106/115 | 2/0 : 10/4 | 0/0 : 0/0 | 0/0 : 3/2 | 0/0 : 1/1 | 46.96/47.73/52.40 : 25.05/37.16/120.31 | 0.987/1.000 | 2/2 matched & disjoint |
| triangle | 82/95 : 121/132 | 3/3 : 19/17 | 0/0 : 0/0 | 0/0 : 2/2 | 0/0 : 2/2 | -/-/- : -/-/- | 0.970/0.979 | 2/2 matched & disjoint |
| fanin | 31/34 : 30/33 | 3/3 : 3/3 | 0/0 : 0/0 | 0/0 : 1/1 | 0/0 : 0/0 | -/-/- : -/-/- | 0.837/0.848 | 2/2 matched & disjoint |
| fanout | 60/67 : 66/74 | 2/0 : 5/3 | 0/0 : 0/0 | 0/0 : 1/1 | 0/0 : 0/0 | -/-/- : -/-/- | 0.928/0.937 | 2/2 matched & disjoint |
| fixed | 12/14 : 12/14 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | 0/0 : 0/0 | -/-/- : -/-/- | 0.988/0.921 | 2/2 matched & disjoint |

| Workload | CPU non-idle % per node A:B | Min internal/PSRAM free B A:B | Lifetime min internal/PSRAM B A:B | Peak observed receipt slots A:B | Readback nudges A:B |
| --- | --- | --- | --- | --- | --- |
| mixed | 51.6/52.0/48.0 : 66.1/61.7/64.4 | 72403/790792 : 72063/790792 | 34500/785612 : 34552/785612 | 4/4 | 0/0 |
| bidi_mixed | 67.3/65.3/18.1 : 64.0/63.5/17.6 | 72147/790792 : 72403/790792 | 34500/785612 : 34500/785612 | 6/5 | 0/0 |
| triangle | 62.2/60.4/62.7 : 50.1/49.4/53.7 | 72147/790792 : 72403/790792 | 34500/785612 : 34500/785612 | 6/6 | 0/0 |
| fanin | 41.9/35.0/35.2 : 47.1/43.5/40.1 | 71879/790792 : 72403/790792 | 33756/785612 : 33756/785612 | 6/6 | 0/0 |
| fanout | 36.1/41.7/36.9 : 45.8/49.0/43.9 | 72403/790792 : 72403/790792 | 33284/785612 : 33284/785612 | 6/6 | 0/0 |
| fixed | 28.8/28.8/15.0 : 38.9/38.7/17.0 | 72403/790792 : 72403/790792 | 33284/785612 : 33284/785612 | 5/5 | 0/0 |

## Final fixed-pair 2-node vs 3-node
Same mode, same measured roles and same physical pair identity (compared internally, not exported). The third node in the 2-node case did not participate. These are separate runs, not ABBA across rosters; differences may include environmental/run-order drift.

| Run 2 / run 3 | Workload/mode | Mean ms 2/3 (%3 over2) | P95 ms 2/3 | Host KiB/s 2/3 | Local KiB/s 2/3 | Comparable |
| --- | --- | --- | --- | --- | --- | --- |
| final-2node/final-3node | fixed/0 | 31.89/35.10 (+10.1%) | 62.44/72.79 | 96.71/89.42 | 125.41/113.95 | yes |
| final-2node/final-3node | fixed/80 | 29.69/33.30 (+12.2%) | 58.19/58.48 | 102.03/92.88 | 134.71/120.11 | yes |
| final-2node-remain/final-3node | bidi/0 | 79.20/86.19 (+8.8%) | 109.36/121.13 | 165.97/151.48 | 202.02/185.65 | yes |
| final-2node-remain/final-3node | bidi/80 | 71.94/87.01 (+20.9%) | 97.46/128.80 | 181.35/150.66 | 222.41/183.89 | yes |
| final-2node-remain/final-3node | bidi_mixed/0 | 114.53/118.59 (+3.6%) | 163.67/173.13 | 119.81/117.72 | 139.70/134.91 | yes |
| final-2node-remain/final-3node | bidi_mixed/80 | 115.50/113.71 (-1.6%) | 158.25/171.31 | 120.26/120.72 | 138.53/140.71 | yes |
| final-2node-remain/final-3node | fixed2/0 | 67.08/60.53 (-9.8%) | 105.92/102.51 | 99.41/108.04 | 119.27/132.17 | yes |
| final-2node-remain/final-3node | fixed2/80 | 64.34/63.14 (-1.9%) | 98.23/93.87 | 102.85/104.04 | 124.33/126.70 | yes |

## Independent trace probes (never performance cohorts)

| Run | Workload | Mode | Dumps | Events | Overflow |
| --- | --- | --- | --- | --- | --- |
| final-3node | mixed | 0 | 3 | 1142 | 0 |
| final-3node | mixed | 80 | 3 | 986 | 0 |
| final-3node | triangle | 0 | 3 | 871 | 0 |
| final-3node | triangle | 80 | 3 | 767 | 0 |
| TOTAL | - | - | 12 | 3766 | 0 |

## Excluded/incomplete (not aggregated)

- screen-ab/mixed: not completed (46/50 rows)
- screen-owner/bidi_mixed: discarded owner Bidi/SYNC failure: fixture global sequence crossed home, not an algorithm verdict; not completed (0/50 rows)
- final-2node/fixed2: USB ClearCommError at pre-batch read-only STATP; no protocol verdict; fresh epoch re-run separately; not completed (89/100 rows)

Validated boundary snapshots across included cohorts: 88. Distinct measured cohorts are never pooled into a common performance mean.
