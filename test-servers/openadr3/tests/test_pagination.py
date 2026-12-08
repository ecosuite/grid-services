"""skip and limit, which page after filtering, and the per-client page cap."""

from support import event, program, targets


async def make_programs(bl_client, count: int, **fields) -> list[dict]:
    return [await bl_client.post("/programs", program(f"prog-{i:02d}", **fields), status=201)
            for i in range(count)]


async def test_lists_are_in_creation_order_and_paged(bl_client):
    created = await make_programs(bl_client, 60)
    ids = [p["id"] for p in created]
    first = await bl_client.get("/programs")
    assert [p["id"] for p in first] == ids[:50]
    second = await bl_client.get("/programs", params={"skip": 50})
    assert [p["id"] for p in second] == ids[50:]
    assert await bl_client.get("/programs", params={"skip": 60}) == []
    middle = await bl_client.get("/programs", params={"skip": 5, "limit": 3})
    assert [p["id"] for p in middle] == ids[5:8]
    assert await bl_client.get("/programs", params={"limit": 0}) == []


async def test_filters_apply_before_paging(bl_client, prog):
    other = await bl_client.post("/programs", program("prog-2"), status=201)
    mine = []
    for i in range(6):
        await bl_client.post("/events", event(other["id"]), status=201)
        mine.append((await bl_client.post("/events", event(prog["id"]), status=201))["id"])
    pages = []
    for skip in range(0, 8, 2):
        page = await bl_client.get("/events", params={"programID": prog["id"], "skip": skip,
                                                      "limit": 2})
        pages.append([e["id"] for e in page])
    assert pages == [mine[0:2], mine[2:4], mine[4:6], []]


async def test_limit_over_50_or_negative_skip_is_400(bl_client):
    for params in ({"limit": 51}, {"skip": -1}, {"limit": -1}, {"skip": "one"},
                   {"limit": "1.5"}):
        problem = await bl_client.get("/programs", status=400, params=params)
        assert list(params)[0] in problem["detail"]
    await bl_client.get("/programs", status=200, params={"limit": 50})


async def test_a_clients_page_cap_gives_short_pages_until_an_empty_one(make_client, bl_client):
    await make_programs(bl_client, 10)
    capped = await make_client("ven-capped", page_cap=3)
    seen, skip, sizes = [], 0, []
    # Bounded, so that a VTN that ignores skip fails here rather than hangs.
    for _ in range(10):
        page = await capped.get("/programs", params={"skip": skip, "limit": 50})
        sizes.append(len(page))
        if not page:
            break
        seen.extend(p["id"] for p in page)
        skip += len(page)
    assert sizes == [3, 3, 3, 1, 0]
    assert seen == [p["id"] for p in await bl_client.get("/programs")]


async def test_page_cap_of_one_client_does_not_affect_another(make_client, ven_client,
                                                               bl_client):
    await make_programs(bl_client, 5)
    capped = await make_client("ven-capped", page_cap=2)
    assert len(await capped.get("/programs")) == 2
    assert len(await ven_client.get("/programs")) == 5
    assert len(await bl_client.get("/programs")) == 5


async def test_target_filter_matches_any_value_once(bl_client):
    a = await bl_client.post("/programs", program(
        "a", targets=targets(GROUP=["g1", "g2"], ZONE=["z1"])), status=201)
    b = await bl_client.post("/programs", program("b", targets=targets(GROUP=["g2"])),
                             status=201)
    await bl_client.post("/programs", program("c", targets=targets(ZONE=["g1"])), status=201)
    await bl_client.post("/programs", program("d"), status=201)
    found = await bl_client.get("/programs", params=[
        ("targetType", "GROUP"), ("targetValues", "g1"), ("targetValues", "g2")])
    assert [p["id"] for p in found] == [a["id"], b["id"]]
    found = await bl_client.get("/programs", params=[
        ("targetType", "GROUP"), ("targetValues", "g1"), ("targetValues", "g2"),
        ("limit", "1"), ("skip", "1")])
    assert [p["id"] for p in found] == [b["id"]]


async def test_target_type_without_values_is_400(bl_client):
    await bl_client.get("/programs", status=400, params={"targetType": "GROUP"})
    await bl_client.get("/events", status=400, params={"targetValues": "g1"})
