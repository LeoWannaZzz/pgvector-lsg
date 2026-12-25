#!/usr/bin/env python3
"""Independent on-disk checks for the temporary nodes in the 047 TAP test.

Decode the actual HNSW pages and replay local-scale estimation, forward
selection and reverse updates without calling pgvector search helpers.
"""

from __future__ import annotations

import copy
import dataclasses
import heapq
import json
import math
from pathlib import Path
import struct
import sys
from typing import Any, Iterable

import psycopg


SCHEMA = "debug_lsg_ondisk"
LSG_TABLE = f"{SCHEMA}.lsg_fixture"
LSG_INDEX = f"{SCHEMA}.lsg_fixture_idx"
NATIVE_TABLE = f"{SCHEMA}.native_fixture"
NATIVE_INDEX = f"{SCHEMA}.native_fixture_idx"
M = 16
# The correctness fixture deliberately searches the complete 1000-row graph
# during dynamic neighbor selection. This removes pairing-heap/tie traversal
# ambiguity from the independent Algorithm-4 oracle; the performance experiment
# remains fixed at ef_construction=64.
EF_CONSTRUCTION = 1000
LSG_TOP_K = 10
LSG_ALPHA = 0.5
DIMENSIONS = 3
PAGE_HEADER_SIZE = 24
ELEMENT_DATA_OFFSET = 72
VECTOR_DATA_OFFSET = 80
VECTOR_SIZE = 20
AVGDIS_OFFSET = ELEMENT_DATA_OFFSET + VECTOR_SIZE
LSG_ELEMENT_SIZE = 104
NATIVE_ELEMENT_SIZE = 96


class GateFailure(RuntimeError):
    """A correctness assertion or safe-lifecycle failure."""


def require(condition: bool, message: str) -> None:
    if not condition:
        raise GateFailure(message)


def u16(data: bytes, offset: int) -> int:
    return struct.unpack_from("<H", data, offset)[0]


def i16(data: bytes, offset: int) -> int:
    return struct.unpack_from("<h", data, offset)[0]


def u32(data: bytes, offset: int) -> int:
    return struct.unpack_from("<I", data, offset)[0]


def f32(value: float) -> float:
    return struct.unpack("<f", struct.pack("<f", value))[0]


def item_pointer(data: bytes, offset: int) -> tuple[int, int] | None:
    high = u16(data, offset)
    low = u16(data, offset + 2)
    offno = u16(data, offset + 4)
    if high == 0xFFFF and low == 0xFFFF:
        return None
    if offno == 0:
        return None
    return ((high << 16) | low, offno)


def location_text(location: tuple[int, int] | None) -> str | None:
    if location is None:
        return None
    return f"{location[0]}:{location[1]}"


def heap_tid_text(location: tuple[int, int] | None) -> str | None:
    if location is None:
        return None
    return f"({location[0]},{location[1]})"


@dataclasses.dataclass
class Element:
    location: tuple[int, int]
    level: int
    deleted: bool
    version: int
    heap_tids: list[tuple[int, int]]
    neighbor_location: tuple[int, int]
    vector: tuple[float, float, float]
    avgdis: float | None
    avgdis_hex: str | None
    tuple_length: int


@dataclasses.dataclass
class NeighborTuple:
    location: tuple[int, int]
    version: int
    count: int
    tids: list[tuple[int, int] | None]
    tuple_length: int


@dataclasses.dataclass
class Snapshot:
    meta: dict[str, Any]
    elements: dict[tuple[int, int], Element]
    neighbors: dict[tuple[int, int], NeighborTuple]
    pages: dict[int, bytes]

    def live_elements(self) -> dict[tuple[int, int], Element]:
        return {
            location: element
            for location, element in self.elements.items()
            if not element.deleted and element.heap_tids
        }

    def neighbor_list(
        self, location: tuple[int, int], layer: int
    ) -> list[tuple[int, int]]:
        element = self.elements[location]
        neighbor = self.neighbors[element.neighbor_location]
        lm = M * 2 if layer == 0 else M
        start = (element.level - layer) * M
        result: list[tuple[int, int]] = []
        for target in neighbor.tids[start : start + lm]:
            if target is None:
                break
            result.append(target)
        return result

    def canonical(self) -> dict[str, Any]:
        return {
            "meta": self.meta,
            "elements": [
                {
                    "location": location_text(element.location),
                    "level": element.level,
                    "deleted": element.deleted,
                    "version": element.version,
                    "heap_tids": [heap_tid_text(tid) for tid in element.heap_tids],
                    "neighbor_location": location_text(element.neighbor_location),
                    "vector_hex": [struct.pack("<f", x).hex() for x in element.vector],
                    "avgdis_hex": element.avgdis_hex,
                    "tuple_length": element.tuple_length,
                }
                for element in sorted(
                    self.elements.values(), key=lambda item: item.location
                )
            ],
            "neighbors": [
                {
                    "location": location_text(neighbor.location),
                    "version": neighbor.version,
                    "count": neighbor.count,
                    "tids": [location_text(tid) for tid in neighbor.tids],
                    "tuple_length": neighbor.tuple_length,
                }
                for neighbor in sorted(
                    self.neighbors.values(), key=lambda item: item.location
                )
            ],
        }


def relation_pages(connection: psycopg.Connection[Any], relation: str) -> dict[int, bytes]:
    rows = connection.execute(
        """
        SELECT block_number, get_raw_page(%s, block_number)
        FROM generate_series(
          0,
          (pg_relation_size(%s) / current_setting('block_size')::integer)::integer - 1
        ) AS block_number
        ORDER BY block_number
        """,
        (relation, relation),
    ).fetchall()
    return {int(block): bytes(page) for block, page in rows}


def decode_snapshot(connection: psycopg.Connection[Any], relation: str) -> Snapshot:
    pages = relation_pages(connection, relation)
    require(0 in pages, f"{relation} has no metapage")
    meta_page = pages[0]
    meta_lower = u16(meta_page, 12)
    meta = {
        "magic": u32(meta_page, 24),
        "version": u32(meta_page, 28),
        "dimensions": u32(meta_page, 32),
        "m": u16(meta_page, 36),
        "ef_construction": u16(meta_page, 38),
        "entry": location_text((u32(meta_page, 40), u16(meta_page, 44))),
        "entry_level": i16(meta_page, 46),
        "insert_page": u32(meta_page, 48),
        "features": u32(meta_page, 52) if meta_lower >= 56 else 0,
    }
    elements: dict[tuple[int, int], Element] = {}
    neighbors: dict[tuple[int, int], NeighborTuple] = {}

    for block, page in pages.items():
        if block == 0:
            continue
        lower = u16(page, 12)
        require(
            PAGE_HEADER_SIZE <= lower <= len(page),
            f"invalid page lower on {relation} block {block}",
        )
        for item_index in range((lower - PAGE_HEADER_SIZE) // 4):
            word = u32(page, PAGE_HEADER_SIZE + item_index * 4)
            flags = (word >> 15) & 3
            if flags != 1:
                continue
            offset = word & 0x7FFF
            length = (word >> 17) & 0x7FFF
            require(offset + length <= len(page), "line pointer exceeds page")
            payload = page[offset : offset + length]
            tuple_type = payload[0]
            location = (block, item_index + 1)
            if tuple_type == 1:
                level = payload[1]
                deleted = payload[2] != 0
                heap_tids = [
                    pointer
                    for pointer in (
                        item_pointer(payload, 4 + item * 6) for item in range(10)
                    )
                    if pointer is not None
                ]
                neighbor_location = item_pointer(payload, 64)
                require(neighbor_location is not None, "element lacks neighbor tuple")
                vector = struct.unpack_from("<fff", payload, VECTOR_DATA_OFFSET)
                has_lsg_trailer = length == LSG_ELEMENT_SIZE
                avgdis = (
                    struct.unpack_from("<d", payload, AVGDIS_OFFSET)[0]
                    if has_lsg_trailer and not deleted
                    else None
                )
                elements[location] = Element(
                    location,
                    level,
                    deleted,
                    payload[3],
                    heap_tids,
                    neighbor_location,
                    vector,
                    avgdis,
                    payload[AVGDIS_OFFSET : AVGDIS_OFFSET + 8].hex()
                    if has_lsg_trailer and not deleted
                    else None,
                    length,
                )
            elif tuple_type == 2:
                count = u16(payload, 2)
                require(4 + count * 6 <= length, "neighbor tuple is truncated")
                neighbors[location] = NeighborTuple(
                    location,
                    payload[1],
                    count,
                    [item_pointer(payload, 4 + item * 6) for item in range(count)],
                    length,
                )

    for element in elements.values():
        require(
            element.neighbor_location in neighbors,
            f"missing neighbor tuple for element {location_text(element.location)}",
        )
    return Snapshot(meta, elements, neighbors, pages)


def squared_l2(left: Iterable[float], right: Iterable[float]) -> float:
    """Replay vector_l2_squared_distance's float32 accumulator."""
    distance = f32(0.0)
    for left_value, right_value in zip(left, right):
        difference = f32(f32(left_value) - f32(right_value))
        distance = f32(distance + f32(difference * difference))
    return float(distance)


def lsg_distance(
    distance: float, left_avgdis: float, right_avgdis: float
) -> float:
    require(left_avgdis > 0 and right_avgdis > 0, "LSG distance needs positive avgdis")
    return math.pow(distance, 2.0 * LSG_ALPHA) / math.pow(
        left_avgdis * right_avgdis, LSG_ALPHA
    )


def candidate_distance(
    snapshot: Snapshot,
    location: tuple[int, int],
    query: tuple[float, float, float],
    *,
    use_lsg: bool,
    query_avgdis: float,
) -> float:
    element = snapshot.elements[location]
    distance = squared_l2(element.vector, query)
    if use_lsg:
        require(element.avgdis is not None, "candidate has no avgdis")
        distance = lsg_distance(distance, element.avgdis, query_avgdis)
    return distance


def search_layer(
    snapshot: Snapshot,
    query: tuple[float, float, float],
    entry_points: list[tuple[int, int]],
    *,
    ef: int,
    layer: int,
    use_lsg: bool,
    query_avgdis: float,
) -> list[tuple[tuple[int, int], float]]:
    """Independent replay of the on-disk HnswSearchLayer candidate semantics."""
    visited: set[tuple[int, int]] = set()
    candidate_heap: list[tuple[float, tuple[int, int]]] = []
    winners: dict[tuple[int, int], float] = {}
    for location in entry_points:
        distance = candidate_distance(
            snapshot,
            location,
            query,
            use_lsg=use_lsg,
            query_avgdis=query_avgdis,
        )
        visited.add(location)
        heapq.heappush(candidate_heap, (distance, location))
        winners[location] = distance

    while candidate_heap:
        current_distance, current = heapq.heappop(candidate_heap)
        _, furthest_distance = max(
            winners.items(), key=lambda item: (item[1], item[0])
        )
        if current_distance > furthest_distance:
            break
        for neighbor in snapshot.neighbor_list(current, layer):
            if neighbor in visited:
                continue
            visited.add(neighbor)
            element = snapshot.elements.get(neighbor)
            if element is None or element.deleted or not element.heap_tids:
                continue
            # HnswSearchLayer refreshes the furthest winner before evaluating
            # every unvisited neighbor because the previous iteration may
            # have changed W.
            _, furthest_distance = max(
                winners.items(), key=lambda item: (item[1], item[0])
            )
            distance = candidate_distance(
                snapshot,
                neighbor,
                query,
                use_lsg=use_lsg,
                query_avgdis=query_avgdis,
            )
            always_add = len(winners) < ef
            if not always_add and not distance < furthest_distance:
                continue
            if element.level < layer:
                continue
            heapq.heappush(candidate_heap, (distance, neighbor))
            winners[neighbor] = distance
            if len(winners) > ef:
                drop_location, _ = max(
                    winners.items(), key=lambda item: (item[1], item[0])
                )
                del winners[drop_location]

    return sorted(winners.items(), key=lambda item: (item[1], item[0]), reverse=True)


def independent_avgdis(
    snapshot: Snapshot, query: tuple[float, float, float]
) -> tuple[float, list[tuple[int, int]]]:
    entry = parse_location(snapshot.meta["entry"])
    require(entry is not None, "LSG metapage has no entry point")
    require(snapshot.elements[entry].level >= 1, "LSG entry is not on L1")
    candidates = search_layer(
        snapshot,
        query,
        [entry],
        ef=LSG_TOP_K,
        layer=1,
        use_lsg=False,
        query_avgdis=0.0,
    )
    require(candidates, "independent L1 search found no avgdis candidates")
    # Production divides by the actual candidate count when count < top-K.
    return (
        sum(distance for _, distance in candidates) / len(candidates),
        [location for location, _ in candidates],
    )


def select_neighbors_with_pruned(
    snapshot: Snapshot,
    candidates: list[tuple[tuple[int, int], float]],
    *,
    limit: int,
    use_lsg: bool,
    sort_candidates: bool,
) -> tuple[list[tuple[int, int]], tuple[int, int] | None]:
    """Independent Algorithm-4 replay for a new on-disk element."""
    work = [(location, f32(distance)) for location, distance in candidates]
    if len(work) <= limit:
        return [location for location, _ in work], None
    if sort_candidates:
        # Production uses distance descending. Its equal-distance pointer order
        # is intentionally not treated as stable; TID is only an oracle-local
        # normalization for otherwise equivalent outcomes.
        work.sort(key=lambda item: (item[1], item[0]), reverse=True)
    selected: list[tuple[tuple[int, int], float]] = []
    rejected: list[tuple[tuple[int, int], float]] = []
    while work and len(selected) < limit:
        location, query_distance = work.pop()  # nearest; input is furthest first
        candidate = snapshot.elements[location]
        closer = True
        for selected_location, _ in selected:
            selected_element = snapshot.elements[selected_location]
            # Production stores this temporary in a float before optionally
            # applying the LSG transform, then stores the transformed value
            # back into the float.
            inter_distance = f32(
                squared_l2(candidate.vector, selected_element.vector)
            )
            if use_lsg:
                require(
                    candidate.avgdis is not None
                    and selected_element.avgdis is not None,
                    "selected LSG candidate has no avgdis",
                )
                inter_distance = lsg_distance(
                    inter_distance, candidate.avgdis, selected_element.avgdis
                )
            if f32(inter_distance) <= query_distance:
                closer = False
                break
        if closer:
            selected.append((location, query_distance))
        else:
            rejected.append((location, query_distance))
    for item in rejected:
        if len(selected) >= limit:
            break
        selected.append(item)
    # Reconstruct the production pruned pointer: first unfilled rejected
    # candidate, otherwise the furthest still-unprocessed candidate.
    selected_locations = {location for location, _ in selected}
    pruned = next(
        (location for location, _ in rejected if location not in selected_locations),
        None,
    )
    if pruned is None and work:
        pruned = work[0][0]
    return [location for location, _ in selected], pruned


def select_neighbors(
    snapshot: Snapshot,
    candidates: list[tuple[tuple[int, int], float]],
    *,
    limit: int,
    use_lsg: bool,
) -> list[tuple[int, int]]:
    selected, _ = select_neighbors_with_pruned(
        snapshot,
        candidates,
        limit=limit,
        use_lsg=use_lsg,
        sort_candidates=False,
    )
    return selected


def independent_neighbors(
    snapshot: Snapshot,
    query: tuple[float, float, float],
    query_avgdis: float,
    level: int,
) -> tuple[
    dict[int, list[tuple[int, int]]],
    dict[int, list[tuple[int, int]]],
]:
    entry = parse_location(snapshot.meta["entry"])
    require(entry is not None, "metapage entry is invalid")
    entry_level = snapshot.elements[entry].level
    entry_points = [entry]
    for layer in range(entry_level, level, -1):
        entry_points = [
            location
            for location, _ in search_layer(
                snapshot,
                query,
                entry_points,
                ef=1,
                layer=layer,
                use_lsg=False,
                query_avgdis=query_avgdis,
            )
        ]
    output: dict[int, list[tuple[int, int]]] = {}
    trace: dict[int, list[tuple[int, int]]] = {}
    for layer in range(min(level, entry_level), -1, -1):
        use_lsg = layer == 0
        candidates = search_layer(
            snapshot,
            query,
            entry_points,
            ef=EF_CONSTRUCTION,
            layer=layer,
            use_lsg=use_lsg,
            query_avgdis=query_avgdis,
        )
        trace[layer] = [location for location, _ in candidates]
        output[layer] = select_neighbors(
            snapshot,
            candidates,
            limit=M * 2 if layer == 0 else M,
            use_lsg=use_lsg,
        )
        entry_points = [location for location, _ in candidates]
    return output, trace


def apply_reverse_neighbors(
    snapshot: Snapshot,
    new_location: tuple[int, int],
    forward_neighbors: list[tuple[int, int]],
    layer: int,
) -> None:
    """Replay reverse updates with the metric and capacity of this layer."""
    limit = M * 2 if layer == 0 else M
    for neighbor_location in forward_neighbors:
        neighbor = snapshot.elements[neighbor_location]
        neighbor_tuple = snapshot.neighbors[neighbor.neighbor_location]
        current = snapshot.neighbor_list(neighbor_location, layer)
        start = (neighbor.level - layer) * M
        if len(current) < limit:
            neighbor_tuple.tids[start + len(current)] = new_location
            continue

        require(neighbor.avgdis is not None, "neighbor lacks avgdis")
        candidates = [
            (location, candidate_distance(
                snapshot, location, neighbor.vector,
                use_lsg=layer == 0, query_avgdis=neighbor.avgdis,
            ))
            for location in [*current, new_location]
        ]
        selected, pruned = select_neighbors_with_pruned(
            snapshot,
            candidates,
            limit=limit,
            use_lsg=layer == 0,
            sort_candidates=True,
        )
        if new_location not in selected:
            continue
        require(
            pruned is not None and pruned in current,
            "reverse-neighbor oracle could not identify the pruned element",
        )
        replace_at = current.index(pruned)
        neighbor_tuple.tids[start + replace_at] = new_location


def add_simulated_element(
    snapshot: Snapshot,
    element: Element,
    forward: dict[int, list[tuple[int, int]]],
) -> None:
    """Replay a batch row at its observed random level, including L1 promotion."""
    require(element.location not in snapshot.elements, "element already exists")
    require(element.neighbor_location not in snapshot.neighbors, "neighbors already exist")
    snapshot.elements[element.location] = copy.deepcopy(element)
    tids = []
    for layer in range(element.level, -1, -1):
        limit = M * 2 if layer == 0 else M
        tids.extend(forward[layer])
        tids.extend([None] * (limit - len(forward[layer])))
    snapshot.neighbors[element.neighbor_location] = NeighborTuple(
        element.neighbor_location,
        element.version,
        len(tids),
        tids,
        (4 + len(tids) * 6 + 7) & ~7,
    )
    for layer in range(element.level, -1, -1):
        apply_reverse_neighbors(snapshot, element.location, forward[layer], layer)
    if element.level == 1:
        entry = parse_location(snapshot.meta["entry"])
        require(entry is not None, "missing L1 entry")
        if element.avgdis > snapshot.elements[entry].avgdis:
            snapshot.meta["entry"] = location_text(element.location)


def parse_location(value: str | None) -> tuple[int, int] | None:
    if value is None:
        return None
    block, offset = value.split(":")
    return int(block), int(offset)


def element_for_heap_tid(snapshot: Snapshot, heap_tid: str) -> Element:
    matches = [
        element
        for element in snapshot.live_elements().values()
        if heap_tid in {heap_tid_text(value) for value in element.heap_tids}
    ]
    require(len(matches) == 1, f"expected one element for heap TID {heap_tid}")
    return matches[0]


def assert_close(actual: float, expected: float, label: str) -> None:
    tolerance = 1e-9 * max(1.0, abs(actual), abs(expected))
    require(abs(actual - expected) <= tolerance, f"{label}: {actual} != {expected}")


def setup_database(connection: psycopg.Connection[Any]) -> None:
    connection.execute(f"CREATE SCHEMA {SCHEMA}")
    connection.execute(
        f"CREATE TABLE {LSG_TABLE} (id integer PRIMARY KEY, embedding vector(3) NOT NULL)"
    )
    connection.execute(
        f"""
        INSERT INTO {LSG_TABLE}
        SELECT i,
               ARRAY[
                 1000 + i * 0.013,
                 2000 + ((i * 37) % 997) * 0.017,
                 3000 + ((i * 101) % 991) * 0.019
               ]::vector
        FROM generate_series(1, 1000) AS i
        """
    )
    connection.execute("SET max_parallel_maintenance_workers = 0")
    connection.execute(
        f"""
        CREATE INDEX lsg_fixture_idx ON {LSG_TABLE}
        USING hnsw (embedding vector_l2_ops)
        WITH (
          m = {M}, ef_construction = {EF_CONSTRUCTION},
          use_lsg = true, lsg_alpha = {LSG_ALPHA},
          lsg_top_k = {LSG_TOP_K}
        )
        """
    )

    connection.execute(
        f"CREATE TABLE {NATIVE_TABLE} (id integer PRIMARY KEY, embedding vector(3) NOT NULL)"
    )
    connection.execute(
        f"""
        INSERT INTO {NATIVE_TABLE}
        SELECT i, ARRAY[i, i * 2, i * 3]::vector
        FROM generate_series(1, 32) AS i
        """
    )
    connection.execute(
        f"CREATE INDEX native_fixture_idx ON {NATIVE_TABLE} "
        "USING hnsw (embedding vector_l2_ops)"
    )

    connection.execute(
        f"CREATE TABLE {SCHEMA}.small_fixture "
        "(id integer PRIMARY KEY, embedding vector(3) NOT NULL)"
    )
    connection.execute(
        f"""
        INSERT INTO {SCHEMA}.small_fixture
        SELECT i, ARRAY[i, i * 2, i * 3]::vector
        FROM generate_series(1, 999) AS i
        """
    )


def run_negative_checks(connection: psycopg.Connection[Any]) -> None:
    native = decode_snapshot(connection, NATIVE_INDEX)
    native_live = native.live_elements()
    require(native.meta["features"] == 0, "native HNSW metapage has LSG feature")
    require(native_live, "native HNSW contains no elements")
    require(
        all(element.tuple_length == NATIVE_ELEMENT_SIZE for element in native_live.values()),
        "native HNSW element unexpectedly has an avgdis trailer",
    )

    connection.execute(f"ALTER INDEX {NATIVE_INDEX} SET (use_lsg = true)")
    mismatch_error = ""
    try:
        connection.execute("SET enable_seqscan = off")
        connection.execute(
            f"SELECT id FROM {NATIVE_TABLE} "
            "ORDER BY embedding <-> '[0,0,0]' LIMIT 1"
        ).fetchone()
    except psycopg.Error as error:
        mismatch_error = str(error)
        connection.rollback()
    finally:
        connection.execute(f"ALTER INDEX {NATIVE_INDEX} SET (use_lsg = false)")
    require(
        "physical format does not match the use_lsg reloption" in mismatch_error,
        "catalog/physical mismatch did not fail closed",
    )

    small_error = ""
    try:
        connection.execute(
            f"CREATE INDEX small_fixture_idx ON {SCHEMA}.small_fixture "
            "USING hnsw (embedding vector_l2_ops) WITH (use_lsg = true)"
        )
    except psycopg.Error as error:
        small_error = str(error)
        connection.rollback()
    require(
        "requires at least 1000 non-NULL vectors" in small_error,
        "small LSG fixture was not rejected",
    )
    require(
        connection.execute(
            "SELECT to_regclass(%s) IS NULL", (f"{SCHEMA}.small_fixture_idx",)
        ).fetchone()[0],
        "failed small-table build left an index relation",
    )


def insert_and_verify(
    connection: psycopg.Connection[Any],
    row_id: int,
    vector: tuple[float, float, float],
    *,
    require_reverse_neighbor: bool = False,
) -> dict[str, Any]:
    before = decode_snapshot(connection, LSG_INDEX)
    expected_avgdis, _ = independent_avgdis(before, vector)
    heap_tid = connection.execute(
        f"INSERT INTO {LSG_TABLE} VALUES (%s, %s::vector) RETURNING ctid::text",
        (row_id, str(list(vector))),
    ).fetchone()[0]
    after = decode_snapshot(connection, LSG_INDEX)
    element = element_for_heap_tid(after, heap_tid)
    require(element.location not in before.elements, "INSERT reused a live element slot")
    expected_neighbors, neighbor_candidates = independent_neighbors(
        before, vector, expected_avgdis, element.level
    )
    require(
        element.tuple_length == LSG_ELEMENT_SIZE,
        "dynamic element lacks the LSG physical trailer",
    )
    require(
        element.avgdis is not None and math.isfinite(element.avgdis) and element.avgdis > 0,
        "dynamic element has an invalid avgdis trailer",
    )
    assert_close(element.avgdis, expected_avgdis, "independent avgdis oracle")
    actual_neighbors: dict[int, list[tuple[int, int]]] = {}
    for layer, expected in expected_neighbors.items():
        actual = after.neighbor_list(element.location, layer)
        actual_neighbors[layer] = actual
        # Neighbor tuple order is not a declared HNSW invariant.  Compare the
        # independently selected physical TID set, ignoring order.
        require(
            sorted(actual) == sorted(expected),
            (
                f"layer {layer} normalized neighbor set differs from oracle: "
                f"actual={[location_text(item) for item in sorted(actual)]}, "
                f"expected={[location_text(item) for item in sorted(expected)]}, "
                "candidates="
                f"{[location_text(item) for item in neighbor_candidates[layer]]}"
            ),
        )
    reverse_neighbor_persisted = any(
        element.location in after.neighbor_list(neighbor, 0)
        for neighbor in actual_neighbors[0]
    )
    if require_reverse_neighbor:
        require(
            reverse_neighbor_persisted,
            "no reverse neighbor tuple persisted the new element",
        )
    touched_pages = sorted(
        block
        for block, page in after.pages.items()
        if before.pages.get(block) != page
    )
    require(element.location[0] in touched_pages, "element page did not change")
    require(
        element.neighbor_location[0] in touched_pages,
        "neighbor page did not change",
    )
    return {
        "index_tid": location_text(element.location),
        "level": element.level,
        "touched_page_blocks": touched_pages,
    }


def run_positive_checks(connection: psycopg.Connection[Any]) -> None:
    initial = decode_snapshot(connection, LSG_INDEX)
    require(initial.meta["version"] == 1, "unexpected HNSW format version")
    require(initial.meta["features"] == 1, "LSG metapage feature is absent")
    require(initial.meta["m"] == M, "metapage m differs")
    require(initial.meta["ef_construction"] == EF_CONSTRUCTION, "metapage ef differs")
    live = initial.live_elements()
    require(len(live) == 1000, "initial fixture element count differs")
    require(
        all(
            element.tuple_length == LSG_ELEMENT_SIZE
            and element.avgdis is not None
            and element.avgdis > 0
            for element in live.values()
        ),
        "initial LSG fixture has malformed trailers",
    )

    # Runtime LSG levels use C's pg_global_prng_state. SQL setseed()/random()
    # has a distinct state on PostgreSQL 16 and cannot force a level. Verify
    # each actual single-row result, and keep inserting bounded deterministic
    # vectors until the real 1% path produces one L1 element.
    left: dict[str, Any] | None = None
    for attempt in range(1, 2001):
        row_id = 1000 + attempt
        result = insert_and_verify(
            connection,
            row_id,
            (-10000.0 - attempt, -20000.0 - attempt * 2, -30000.0 - attempt * 3),
        )
        if result["level"] == 1:
            left = result
            break
    require(left is not None, "no runtime L1 element observed after 2000 inserts")
    entry_after_left = decode_snapshot(connection, LSG_INDEX).meta["entry"]
    require(
        entry_after_left == left["index_tid"],
        "high-avgdis dynamic L1 element did not update metapage entry",
    )
    require(
        0 in left["touched_page_blocks"],
        "dynamic L1 entry update did not persist a metapage write",
    )
    next_id = row_id + 1
    insert_and_verify(connection, next_id, (1.0, 0.0, 0.0))
    insert_and_verify(
        connection,
        next_id + 1,
        (0.0, 0.0, 0.0),
        require_reverse_neighbor=True,
    )

    batch_vectors = [
        (4000.0 + item * 1.25, 5000.0 + item * 2.5, 6000.0 + item * 3.75)
        for item in range(2)
    ]
    before_batch = decode_snapshot(connection, LSG_INDEX)
    values_sql = ", ".join(["(%s, %s::vector)"] * len(batch_vectors))
    parameters: list[Any] = []
    batch_start_id = next_id + 100
    for offset, vector in enumerate(batch_vectors):
        parameters.extend([batch_start_id + offset, str(list(vector))])
    returned = connection.execute(
        f"INSERT INTO {LSG_TABLE} (id, embedding) VALUES {values_sql} "
        "RETURNING id, ctid::text",
        parameters,
    ).fetchall()
    after_batch = decode_snapshot(connection, LSG_INDEX)
    returned_by_id = {int(row_id): heap_tid for row_id, heap_tid in returned}
    actual_by_id = {
        row_id: element_for_heap_tid(after_batch, heap_tid)
        for row_id, heap_tid in returned_by_id.items()
    }
    simulation = copy.deepcopy(before_batch)
    for offset, vector in enumerate(batch_vectors):
        row_id = batch_start_id + offset
        element = actual_by_id[row_id]
        require(
            element.tuple_length == LSG_ELEMENT_SIZE
            and element.avgdis is not None
            and element.avgdis > 0,
            "batch INSERT lacks a valid LSG trailer",
        )
        # Replay each VALUES row against the graph state produced by all
        # preceding rows in the same statement. This includes their forward
        # tuples and independently replayed reverse-neighbor mutations.
        expected_avgdis, _ = independent_avgdis(simulation, vector)
        assert_close(element.avgdis, expected_avgdis, "batch avgdis oracle")
        expected_neighbors, _ = independent_neighbors(
            simulation, vector, expected_avgdis, element.level
        )
        require(expected_neighbors[0], "batch oracle selected no L0 neighbors")
        add_simulated_element(simulation, element, expected_neighbors)
    require(len(returned) == len(batch_vectors), "batch affected-row count differs")
    require(simulation.meta["entry"] == after_batch.meta["entry"], "batch entry differs")
    for location, element in simulation.live_elements().items():
        for layer in range(element.level + 1):
            require(
                sorted(simulation.neighbor_list(location, layer))
                == sorted(after_batch.neighbor_list(location, layer)),
                f"batch L{layer} adjacency differs at {location_text(location)}",
            )


def explain_uses_index(connection: psycopg.Connection[Any]) -> bool:
    connection.execute("SET enable_seqscan = off")
    plan = connection.execute(
        f"EXPLAIN (FORMAT JSON, COSTS OFF) "
        f"SELECT id FROM {LSG_TABLE} "
        "ORDER BY embedding <-> '[0,0,0]' LIMIT 10"
    ).fetchone()[0]
    return "lsg_fixture_idx" in json.dumps(plan)


def main() -> None:
    mode, dsn, data_dir = sys.argv[1:]
    require(mode in ("setup", "read"), "invalid check mode")
    with psycopg.connect(dsn, autocommit=True) as connection:
        actual = connection.execute("SHOW data_directory").fetchone()[0]
        require(Path(actual).samefile(data_dir), "unexpected test data directory")
        require(sys.byteorder == "little", "page decoder requires little endian")
        require(connection.execute("SHOW block_size").fetchone()[0] == "8192",
                "page decoder requires 8 KiB pages")
        if mode == "setup":
            setup_database(connection)
            run_positive_checks(connection)
            run_negative_checks(connection)
        require(explain_uses_index(connection), "query plan did not use the LSG index")
        # The TAP parent compares the normalized page contents in memory.
        print(json.dumps(decode_snapshot(connection, LSG_INDEX).canonical(), sort_keys=True))


if __name__ == "__main__":
    main()
