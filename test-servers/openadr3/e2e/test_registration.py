"""Registration, driven from both ends."""

import json

import psycopg
import pytest
from support import requests, simple


def test_register_fetches_a_token_and_creates_its_ven(connection, vtn):
    after = vtn.last_seq()

    state = connection.register()

    assert state["registration"] == "registered"
    assert state["client_id"] == connection.ven_name
    assert state["program_poll_interval_seconds"] is None
    ven = vtn.ven(connection.ven_name)
    assert state["registration_id"] == ven["ven"]["id"]
    # The VEN created its ven, so the VTN bound it to the VEN's client.
    assert ven["client_id"] == connection.oauth_client_id
    sent = requests(vtn.messages(connection.oauth_client_id, after=after))
    token = sent.index(("POST", "/auth/token"))
    programs = sent.index(("GET", "/programs"))
    lookup = sent.index(("GET", "/vens"))
    created = sent.index(("POST", "/vens"))
    assert token < programs < lookup < created


def test_register_uses_a_provisioned_ven(connection, vtn):
    provisioned = vtn.put_ven(connection.ven_name, client_id=connection.oauth_client_id)
    after = vtn.last_seq()

    state = connection.register()

    assert state["registration_id"] == provisioned["ven"]["id"]
    sent = requests(vtn.messages(connection.oauth_client_id, after=after))
    assert ("GET", "/vens") in sent
    assert ("POST", "/vens") not in sent


def test_unregister_leaves_the_ven_on_the_vtn(registered, vtn):
    registration_id = registered.state()["registration_id"]
    after = vtn.last_seq()

    registered.run("unregister")

    assert registered.state()["registration"] == "unregistered"
    # OpenADR 3 has no deregistration: the ven stays, and nothing was asked
    # of the VTN.
    assert vtn.ven(registered.ven_name)["ven"]["id"] == registration_id
    assert [m for m in vtn.messages(registered.oauth_client_id, after=after)
            if m["method"] != "GET"] == []


def test_connection_test_reports_registration(connection, vtn):
    before = connection.run("test")
    assert "is not registered" in before["message"]
    assert before["result"] == {"registered": False, "client_id": None}

    connection.register()
    after = connection.run("test")

    registration_id = connection.state()["registration_id"]
    assert f"is registered as {registration_id}" in after["message"]
    assert after["result"] == {"registered": True, "client_id": connection.ven_name}
    # A test never registers or unregisters.
    assert connection.state()["registration"] == "registered"


def test_restart_resumes_registration(registered, vtn):
    registration_id = registered.state()["registration_id"]
    after = vtn.last_seq()

    registered.run("reload_config")

    # The restarted connection fetches a token and checks its ven and its
    # program, rather than registering again, then polls. A poll of the old
    # runner may come first; it has a token already, so the new runner's
    # requests start at its token request.
    token = vtn.wait_for_message(registered.oauth_client_id, "POST", "/auth/token", after)
    vtn.wait_for_message(registered.oauth_client_id, "GET", "/events", token["seq"])
    resumed = requests(vtn.messages(registered.oauth_client_id, after=token["seq"] - 1))
    sent = requests(vtn.messages(registered.oauth_client_id, after=after))
    assert resumed[0] == ("POST", "/auth/token")
    assert ("GET", f"/vens/{registration_id}") in resumed
    assert ("GET", "/programs") in resumed
    assert ("POST", "/vens") not in sent
    state = registered.state()
    assert state["registration"] == "registered"
    assert state["registration_id"] == registration_id


def test_wrong_secret_fails_registration(connection, vtn):
    vtn.put_client(connection.oauth_client_id, "not-the-connections-secret")
    after = vtn.last_seq()

    command = connection.run("register", expect="failed")

    assert "client credentials" in command["message"]
    assert "invalid_client" in command["message"]
    assert connection.state()["registration"] == "error"
    [token] = vtn.messages(connection.oauth_client_id, "POST", "/auth/token", after)
    assert token["status"] == 400
    assert token["response"]["error"] == "invalid_client"


def test_missing_program_fails_registration(make_connection, vtn):
    connection = make_connection(program_name="e2e-no-such-program")

    command = connection.run("register", expect="failed")

    assert 'the VTN has no program named "e2e-no-such-program"' in command["message"]
    assert connection.state()["registration"] == "error"
    assert vtn.ven(connection.ven_name) is None


def test_vtn_deleting_the_ven_cancels_the_registration(registered, vtn):
    vtn.delete_ven(registered.ven_name)

    registered.wait_for_activity("The program cancelled this connection's registration")
    assert registered.state()["registration"] == "unregistered"
    assert f"The VTN no longer has VEN {registered.ven_name}" in registered.activity()


def test_recreated_program_is_found_again(registered, vtn, program, make_program):
    name = program["programName"]
    # The old program steps aside, so the new one can take its name before
    # the old one goes and the VEN looks it up.
    vtn.replace_program(program["id"], programName=f"{name}-old")
    recreated = make_program(name)

    vtn.delete_program(program["id"])

    registered.wait_for_activity(f"The VTN no longer has program {name} under id "
                                 f"{program['id']}")
    registered.wait_for_activity("Registering again")
    event = vtn.create_event(recreated["id"], [simple(1)])
    row = registered.wait_for_event(event["id"])
    assert row["market_context"] == name
    assert registered.state()["registration"] == "registered"


def test_activity_carries_a_json_exchange_without_secrets(connection, vtn):
    connection.run("test")
    connection.register()
    connection.run("unregister")

    exchanges = [connection.wait_for_activity_entry(fragment)["detail"]["exchange"]
                 for fragment in ("Connection test passed", "Registered with the program")]
    for exchange in exchanges:
        assert [m["direction"] for m in exchange][:2] == ["to_program", "from_program"]
        for message in exchange:
            assert message["format"] == "json"
            assert message["direction"] in ("to_program", "from_program")
            assert {"direction", "at", "format", "body"} <= set(message)
            if "access_token" in message["body"]:
                assert json.loads(message["body"])["access_token"] == "[redacted]"
            if message.get("url", "").endswith("/auth/token"):
                assert "client_secret=[redacted]" in message["body"]
    everything = json.dumps([e["detail"] for e in connection.activity_entries()])
    assert connection.secret not in everything
    assert "Bearer " not in everything


def test_registered_connection_cannot_move_to_another_vtn(registered):
    with pytest.raises(psycopg.errors.ObjectNotInPrerequisiteState):
        registered.update_settings(vtn_url="https://another-vtn.example/openadr3/3.0.1")
    with pytest.raises(psycopg.errors.ObjectNotInPrerequisiteState):
        registered.update_settings(program_name="another-program")

    registered.run("unregister")
    registered.update_settings(vtn_url="https://another-vtn.example/openadr3/3.0.1")
