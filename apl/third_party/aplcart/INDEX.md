# APLcart catalogue projection

Pinned upstream revision: `ecb15db9011e7afe2da73c4092646d9b2b215c1a`. Count: **3770** records, 12 classes, 33 categories.

All source row IDs (one-based TSV line numbers including its header) are represented. Reference mode cannot insert or execute any of these records, including rows also present in the curated catalogue. The reference is deliberately not a byte-for-byte redistribution of table.tsv. All filtering is an AIRPL editorial choice, not a license exclusion or an assessment that these records are malicious. 0 upstream records lack syntax. All TIO/DOCS URLs are excluded, formatting/control characters neutralised, and no upstream fonts or web scripts are shipped.

- 1955 records include display-only syntax, description, classification and aliases.
- 1807 records retain a description and classification but no pattern or upstream keyword text. Where available, a bounded bare symbol, command name or error number is kept as a search alias, not an invocation. Search by description, name, category, class or source row (e.g. `#469`).
- 8 additional records retain only a neutral label, source ID and class/category: seven rows matched the conservative review screen for factorisation/cipher topics and one concerns music play-list generation. No original text or aliases from these rows are distributed. Use their source IDs to locate them.

## Neutral records

| Source row | Category |
|---:|---|
| 1055 | Mathematical |
| 1131 | Mathematical |
| 1642 | Mathematical |
| 1681 | Mathematical |
| 1682 | Mathematical |
| 1845 | Native Files |
| 1921 | Text |
| 2484 | User command |

## Description-only source IDs

Rules are applied in order: first the eight neutral rows above, then class, then category, then syntax marker. The broad final rule intentionally includes harmless Dyalog system/diagnostic syntax; it is not evidence that these functions are unsafe or unsupported. Ranges are inclusive.

- **Category: Graphical Output** (2): 1809, 2192
- **Category: Native Files** (8): 1439–1440, 1613, 1724, 1794, 1824, 1846, 2160
- **Category: System** (125): 166–168, 219–221, 730, 869, 985–989, 992, 994, 1081–1082, 1085, 1094, 1155, 1157, 1219, 1221–1226, 1288–1289, 1334–1335, 1406, 1430, 1443, 1478, 1510, 1537, 1540, 1564, 1569, 1581, 1587, 1591, 1604–1605, 1611, 1615, 1622, 1663, 1676–1677, 1696, 1704, 1727, 1730, 1755, 1764, 1773, 1776, 1778–1780, 1791, 1795, 1828–1829, 1842–1843, 1847–1848, 1867, 1870, 1876, 1890, 1905, 1910–1914, 1949, 1980, 1983, 1993, 1997–1998, 2000, 2051, 2058, 2061–2062, 2091, 2112, 2138, 2179, 2181, 2195, 2213, 2290, 2451–2452, 2576, 2648, 2684, 2686, 2758, 2763–2765, 2767, 2791–2792, 2895, 3721–3722, 3752, 3755–3758, 3760, 3762–3763, 3765
- **Category: System Function** (3): 1460, 1515, 2577
- **Class: GUI Object** (74): 2819–2892
- **Class: I-beam** (134): 2335–2410, 2578–2579, 2696–2720, 2762, 2783, 2793–2818, 2931–2933
- **Class: Non-syntax** (139): 2331, 2455–2462, 2475–2483, 2485–2569, 2649–2653, 2655–2657, 2680, 2683, 2732–2754, 2930, 3723–3724
- **Class: System** (301): 226–526
- **System, I-beam, execute, URL or session marker in syntax** (1021): 162–163, 642–657, 729, 774–775, 863–868, 984, 990–991, 993, 1079–1080, 1083, 1153–1154, 1156, 1220, 1238–1239, 1280, 1286–1287, 1343–1347, 1387–1389, 1407, 1438, 1441, 1490, 1504, 1509, 1511, 1516, 1523, 1527, 1529, 1539, 1541, 1554, 1557, 1567, 1573–1576, 1728, 1767–1768, 1774, 1781–1788, 1806, 1813, 1825, 1835, 1840–1841, 1854, 1865–1866, 1869, 1871–1872, 1887–1888, 1892, 1909, 1916–1917, 1927, 1942–1943, 1945–1946, 1948, 1954, 1960, 1995–1996, 1999, 2012, 2030, 2032, 2040, 2044, 2050, 2076, 2083–2085, 2100–2102, 2105, 2114, 2194, 2214, 2220, 2241, 2253, 2258, 2275, 2277, 2296–2297, 2311, 2411–2423, 2573–2575, 2584–2586, 2647, 2685, 2689, 2721–2722, 2757, 2766, 2773, 2780, 2784–2785, 2787–2790, 2896–2929, 2938, 2940, 2943–3720, 3725–3751, 3759, 3764, 3766–3771

## Categories

| Category | Rows |
|---|---:|
| Action | 8 |
| Array Properties | 60 |
| Boolean/Logical | 175 |
| Circular/Trigonometric | 58 |
| Comparison | 75 |
| Composition | 13 |
| Container Objects | 14 |
| Data Conversion | 105 |
| Data Representation | 5 |
| Definition | 17 |
| Error Message | 830 |
| Expression | 119 |
| Function Application | 121 |
| Graphical Output | 9 |
| Identity | 7 |
| Index Generation | 112 |
| Information | 6 |
| Input & Selection | 16 |
| Iteration | 8 |
| Mathematical | 618 |
| Menu | 4 |
| Miscellaneous | 11 |
| Native Files | 9 |
| Resource | 6 |
| Selection | 120 |
| Sets | 63 |
| Storage | 12 |
| Structural | 259 |
| System | 229 |
| System Command | 41 |
| System Function | 280 |
| Text | 265 |
| User command | 95 |

## Classes

| Class | Rows |
|---|---:|
| Constant | 877 |
| Dfn | 562 |
| Dop | 182 |
| Expression | 116 |
| GUI Object | 74 |
| I-beam | 134 |
| Non-syntax | 140 |
| Primitive | 224 |
| Syntax | 105 |
| System | 301 |
| Tacit | 1053 |
| Tradfn | 2 |
