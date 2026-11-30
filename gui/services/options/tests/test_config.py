"""Parsing the ``options:`` section: off by default, caps that fail closed."""

from __future__ import annotations

import dataclasses

import pytest

from gui.services.options import config

USD = "fa4a180ac326e67ea289b869e3448256f6af05721f7cf934cb9901baa6b7a99d"


def _section(**overrides) -> dict:
    section = {
        "enabled": True,
        "wallet": {"port": 9356, "cert_path": "/w/private_wallet.crt", "key_path": "/w/k.key"},
        "quote_asset_id": USD,
        "contract_xch": 20,
        "expiries": ["2026-12-01T13:00:00Z"],
        "call_strikes_pct": [100, 110],
        "put_strikes_pct": [90],
        "limits": {
            "max_locked_xch": 100,
            "max_locked_quote": 150.5,
            "max_contracts": 10,
            "max_contracts_per_expiry": 5,
        },
    }
    section.update(overrides)
    return section


def _parse(**overrides) -> config.OptionsConfig:
    parsed = config.parse({"options": _section(**overrides)})
    assert parsed is not None
    return parsed


@pytest.mark.parametrize(
    "root", [None, {}, {"options": None}, {"options": {"enabled": False}}, {"options": {}}, "x"]
)
def test_absent_or_disabled_means_off(root) -> None:
    assert config.parse(root) is None


def test_defaults_are_conservative() -> None:
    parsed = _parse()

    assert parsed.dry_run is True
    assert parsed.network == config.MAINNET and parsed.address_prefix == "xch"
    assert parsed.fee_mojos == 0
    assert parsed.offer_ttl_seconds == 900
    assert parsed.market.require_book is True
    assert parsed.quote_asset_id.hex() == USD
    assert parsed.quote_unit_mojos == 1000
    assert parsed.contract_xch_mojos == 20 * config.XCH_MOJOS
    assert parsed.expiries == (1796130000,)
    assert parsed.database_path == "data/options_jobs.db"


def test_limits_are_scaled_and_floored() -> None:
    limits = _parse().limits
    assert limits.max_locked_xch == 100 * config.XCH_MOJOS
    assert limits.max_locked_quote == 150_500
    assert (limits.max_contracts, limits.max_contracts_per_expiry) == (10, 5)
    # A cap never rounds up past what was written.
    floored = _parse(limits={**_section()["limits"], "max_locked_quote": 1.2349})
    assert floored.limits.max_locked_quote == 1234


def test_a_missing_cap_is_unset_not_unlimited() -> None:
    limits = _parse(limits={"max_contracts": 3}).limits
    assert limits.max_locked_xch == config.UNSET
    assert limits.max_locked_quote == config.UNSET
    assert limits.max_contracts == 3
    explicit = _parse(limits={**_section()["limits"], "max_locked_xch": "unlimited"})
    assert explicit.limits.max_locked_xch == config.UNLIMITED


@pytest.mark.parametrize("bad", [0, -5, "lots", True, float("inf")])
def test_a_bad_cap_is_refused(bad) -> None:
    with pytest.raises(config.OptionsConfigError, match="max_locked_xch"):
        _parse(limits={**_section()["limits"], "max_locked_xch": bad})


def test_trading_wallet_is_refused_with_the_reason() -> None:
    with pytest.raises(config.OptionsConfigError, match="not supported yet"):
        _parse(wallet={**_section()["wallet"], "mode": "trading"})


def test_dedicated_wallet_must_not_be_the_trading_wallet() -> None:
    root = {
        "chia": {"wallet_host": "localhost", "wallet_port": 9256},
        "options": _section(wallet={**_section()["wallet"], "port": 9256, "host": "127.0.0.1"}),
    }
    with pytest.raises(config.OptionsConfigError, match="trading wallet's RPC port"):
        config.parse(root)
    root["options"]["wallet"]["port"] = 9356
    assert config.parse(root) is not None


@pytest.mark.parametrize(
    "wallet",
    [
        {"cert_path": "c", "key_path": "k"},
        {"port": 9356, "key_path": "k"},
        {"port": 9356, "cert_path": "c"},
        {"port": 99999, "cert_path": "c", "key_path": "k"},
        {"port": "x", "cert_path": "c", "key_path": "k"},
    ],
)
def test_wallet_connection_details_are_required(wallet) -> None:
    with pytest.raises(config.OptionsConfigError):
        _parse(wallet=wallet)


def test_expiries_accept_iso_and_unix_and_need_a_zone() -> None:
    parsed = _parse(expiries=["2026-12-31T13:00:00+00:00", 1796130000, "2026-12-01T13:00:00Z"])
    assert parsed.expiries == (1796130000, 1798722000)
    with pytest.raises(config.OptionsConfigError, match="time zone"):
        _parse(expiries=["2026-12-01T13:00:00"])
    with pytest.raises(config.OptionsConfigError, match="ISO-8601"):
        _parse(expiries=["next friday"])


@pytest.mark.parametrize(
    "overrides",
    [
        {"quote_asset_id": "abc"},
        {"quote_asset_id": None},
        {"contract_xch": 0},
        {"contract_xch": -1},
        {"contract_xch": "big"},
        {"contract_xch": ""},
        {"contract_xch": True},
        {"contract_xch": float("inf")},
        {"contract_xch": 1e300},
        {"contract_xch": -1e300},
        {"contract_xch": 1e-13},
        {"target": {"xch": 1e300}},
        {"target": {"xch": 1, "quote": 1e306}},
        {
            "limits": {
                "max_locked_xch": 1e300,
                "max_locked_quote": 1,
                "max_contracts": 1,
                "max_contracts_per_expiry": 1,
            }
        },
        {"network": "devnet"},
        {"call_strikes_pct": [110, 110]},
        {"call_strikes_pct": [0]},
        {"put_strikes_pct": "90"},
        {"strike_step": 0},
        {"offer_ttl_seconds": 30},
        {"offer_ttl_seconds": 300, "refresh_before_seconds": 300},
        {"fee_mojos": 5},
        {"pricing": {"lock_rate": -1}},
        {"pricing": "cheap"},
        {"market": {"max_spread_pct": 0}},
    ],
)
def test_bad_values_are_refused(overrides) -> None:
    with pytest.raises(config.OptionsConfigError):
        _parse(**overrides)


def test_fee_needs_an_allowance() -> None:
    parsed = _parse(fee_mojos=5, limits={**_section()["limits"], "max_fee_mojos": 10})
    assert parsed.fee_mojos == 5 and parsed.limits.max_fee_mojos == 10


def test_the_chain_is_read_from_coinset_unless_a_node_is_given() -> None:
    parsed = _parse()
    assert not parsed.node.enabled and (parsed.node.host, parsed.node.port) == ("localhost", 8555)
    # Look every half minute while something is waiting; otherwise once an hour.
    assert (parsed.chain_poll_seconds, parsed.chain_refresh_seconds) == (30, 3600)

    own = _parse(
        node={
            "host": "10.0.0.5",
            "port": 8666,
            "cert_path": "/n/c.crt",
            "key_path": "/n/k",
            "ca_cert_path": "/n/ca.crt",
        }
    )
    assert own.node.enabled
    assert (own.node.host, own.node.port, own.node.cert_path) == ("10.0.0.5", 8666, "/n/c.crt")


@pytest.mark.parametrize(
    "overrides, message",
    [
        ({"node": {"cert_path": "/n/c.crt"}}, "both cert_path and key_path"),
        ({"node": {"key_path": "/n/k.key"}}, "both cert_path and key_path"),
        ({"node": "localhost:8555"}, "options.node must be a mapping"),
        ({"node": {"port": 0, "cert_path": "c", "key_path": "k"}}, "port"),
        ({"chain_poll_seconds": 600, "chain_refresh_seconds": 60}, "must not be shorter"),
        ({"chain_poll_seconds": -1}, "chain_poll_seconds"),
    ],
)
def test_bad_chain_settings_are_refused(overrides, message) -> None:
    with pytest.raises(config.OptionsConfigError, match=message):
        _parse(**overrides)


def test_fees_are_fixed_or_follow_the_wallet_s_estimate_under_the_cap() -> None:
    assert (_parse().fee_mojos, _parse().fee_auto) == (0, False)

    fixed = _parse(fee_mojos=500, limits={**_section()["limits"], "max_fee_mojos": 1000})
    assert (fixed.fee_mojos, fixed.fee_auto) == (500, False)

    auto = _parse(fee_mojos="auto", limits={**_section()["limits"], "max_fee_mojos": 1000})
    assert (auto.fee_mojos, auto.fee_auto, auto.limits.max_fee_mojos) == (0, True, 1000)
    # With no cap, "auto" can only ever mean no fee, which is allowed.
    assert _parse(fee_mojos=" Auto ").fee_auto


def test_withdrawals_are_reined_in_by_default() -> None:
    parsed = _parse()
    assert parsed.withdraw_pct == 2.0
    assert parsed.withdraw_min_life_seconds == 180
    assert parsed.withdraw_cooldown_seconds == 300
    assert parsed.max_withdrawals_per_hour == 6
    assert _parse(max_withdrawals_per_hour=0).max_withdrawals_per_hour == 0
    with pytest.raises(config.OptionsConfigError, match="max_withdrawals_per_hour"):
        _parse(max_withdrawals_per_hour=-1)


def test_testnet_uses_testnet_addresses() -> None:
    assert _parse(network="testnet11").address_prefix == "txch"


@pytest.mark.parametrize("raw", ["false", "no", "off", "true", 0, 1, "0"])
@pytest.mark.parametrize("key", ["enabled", "dry_run", "upload_offers"])
def test_a_yes_or_no_setting_must_be_a_real_true_or_false(key, raw) -> None:
    # bool("false") is True: a quoted "false" used to switch the book ON.
    with pytest.raises(config.OptionsConfigError, match=f"{key} must be true or false"):
        config.parse({"options": _section(**{key: raw})})


def test_a_quoted_false_does_not_turn_the_order_book_check_off_or_on() -> None:
    with pytest.raises(config.OptionsConfigError, match="require_book must be true or false"):
        _parse(market={"require_book": "false"})
    assert _parse(market={"require_book": False}).market.require_book is False
    assert _parse().market.require_book is True


def test_yes_or_no_settings_left_empty_take_their_defaults() -> None:
    parsed = _parse(dry_run=None, upload_offers=None)
    assert parsed.dry_run is True and parsed.upload_offers is True
    assert config.parse({"options": {"enabled": None}}) is None


def test_the_app_s_coingecko_key_is_carried_but_never_printed() -> None:
    root = {"options": _section(), "coingecko": {"api_key": " CG-secret "}}
    parsed = config.parse(root)
    assert parsed is not None and parsed.coingecko_api_key == "CG-secret"
    assert "CG-secret" not in repr(parsed)
    assert _parse().coingecko_api_key == ""


def test_splash_is_off_unless_switched_on() -> None:
    assert _parse().splash == config.SplashConfig(False, "http://127.0.0.1:4000")
    on = _parse(splash={"enabled": True}).splash
    assert on.enabled and on.submit_url == "http://127.0.0.1:4000"
    there = _parse(splash={"enabled": True, "submit_url": " http://10.0.0.5:4000 "}).splash
    assert there.submit_url == "http://10.0.0.5:4000"


@pytest.mark.parametrize(
    ("raw", "why"),
    [
        ({"enabled": "true"}, "enabled must be true or false"),
        ({"enabled": True, "submit_url": "127.0.0.1:4000"}, "submit_url is not an http address"),
        ({"submit_url": "http://user:pw@host:4000"}, "must not carry a user name"),
        ("on", "options.splash must be a mapping"),
    ],
)
def test_a_bad_splash_section_is_refused(raw, why) -> None:
    with pytest.raises(config.OptionsConfigError, match=why):
        _parse(splash=raw)


def test_the_dedicated_wallet_must_not_be_the_trading_wallet_s_key() -> None:
    # A second daemon on another port passes the port check, but on the same
    # key it spends the very coins the engine's offers are made of.
    section = _section(wallet={"port": 9356, "cert_path": "c", "key_path": "k", "fingerprint": 77})
    for trading in (77, "77"):
        with pytest.raises(config.OptionsConfigError, match="the trading wallet's key"):
            config.parse({"options": section, "chia": {"wallet_fingerprint": trading}})
    parsed = config.parse({"options": section, "chia": {"wallet_fingerprint": 78}})
    assert parsed is not None and parsed.wallet.fingerprint == 77


def test_a_node_on_another_machine_needs_its_certificate_authority() -> None:
    pair = {"cert_path": "c", "key_path": "k"}
    for host in ("localhost", "127.0.0.1", "::1", "LOCALHOST"):
        assert _parse(node={"host": host, **pair}).node.ca_cert_path == ""
    with pytest.raises(config.OptionsConfigError, match="ca_cert_path is required"):
        _parse(node={"host": "10.0.0.9", **pair})
    far = _parse(node={"host": "10.0.0.9", "ca_cert_path": " /n/private_ca.crt ", **pair}).node
    assert far.ca_cert_path == "/n/private_ca.crt" and not far.local
    # With no node configured there is nothing to check.
    assert not _parse(node={"host": "10.0.0.9"}).node.enabled


def test_an_ipv6_host_in_brackets_is_still_this_machine() -> None:
    pair = {"cert_path": "c", "key_path": "k"}
    assert _parse(node={"host": "[::1]", **pair}).node.local
    assert _parse(node={"host": "::1", **pair}).node.local
    # ...and still the trading wallet's machine, for the port check.
    section = _section(wallet={"host": "[::1]", "port": 9256, "cert_path": "c", "key_path": "k"})
    with pytest.raises(config.OptionsConfigError, match="trading wallet's RPC port"):
        config.parse({"options": section, "chia": {"wallet_host": "::1", "wallet_port": 9256}})


def test_certificate_paths_have_their_home_expanded(monkeypatch) -> None:
    # The TLS libraries the paths go to do not expand ~ themselves.
    monkeypatch.setenv("HOME", "/home/someone")
    monkeypatch.setenv("USERPROFILE", "/home/someone")  # what Windows expands ~ from
    wallet = {"port": 9356, "cert_path": "~/w.crt", "key_path": " ~/w.key "}
    node = {"cert_path": "~/n.crt", "key_path": "/abs/n.key", "ca_cert_path": "~/ca.crt"}
    parsed = _parse(wallet=wallet, node=node)
    assert (parsed.wallet.cert_path, parsed.wallet.key_path) == (
        "/home/someone/w.crt",
        "/home/someone/w.key",
    )
    assert (parsed.node.cert_path, parsed.node.key_path, parsed.node.ca_cert_path) == (
        "/home/someone/n.crt",
        "/abs/n.key",
        "/home/someone/ca.crt",
    )
    assert _parse().node.ca_cert_path == ""


# -- [ROLLING] expiries that roll forward on their own -------------------------------

_FRI_0330 = 1795145400  # 2026-11-20T03:30:00Z, a Friday


def _utc(stamp: int) -> str:
    import datetime

    return datetime.datetime.fromtimestamp(stamp, tz=datetime.UTC).strftime("%a %Y-%m-%d %H:%M")


def test_weekly_is_the_next_two_fridays_at_eight_utc() -> None:
    parsed = _parse(expiries="weekly")
    assert parsed.expiries == () and parsed.expiry_rule == config.ExpiryRule(2, 0)
    assert [_utc(x) for x in parsed.expiry_rule.at(_FRI_0330)] == [
        "Fri 2026-11-20 08:00",
        "Fri 2026-11-27 08:00",
    ]
    # From the end of the stop window (six hours by default): two still quotable.
    assert [_utc(x) for x in parsed.expiries_at(_FRI_0330)] == [
        "Fri 2026-11-27 08:00",
        "Fri 2026-12-04 08:00",
    ]


def test_monthly_is_the_last_friday_of_the_month() -> None:
    parsed = _parse(expiries="Monthly")
    assert [_utc(x) for x in parsed.expiry_rule.at(_FRI_0330)] == [
        "Fri 2026-11-27 08:00",
        "Fri 2026-12-25 08:00",
    ]
    both = _parse(expiries={"weekly": 3, "monthly": 2})
    assert [_utc(x) for x in both.expiry_rule.at(_FRI_0330)] == [
        "Fri 2026-11-20 08:00",
        "Fri 2026-11-27 08:00",
        "Fri 2026-12-04 08:00",
        "Fri 2026-12-25 08:00",
    ]


@pytest.mark.parametrize(
    "raw, message",
    [
        ("daily", "is not a list of dates"),
        ({"weekly": 0, "monthly": 0}, "must be above 0"),
        ({"weekly": 13}, "0 to 12"),
        ({"weekly": True}, "whole number"),
        ({"fortnightly": 1}, "unknown key"),
    ],
)
def test_a_rule_that_makes_no_sense_is_refused(raw, message) -> None:
    with pytest.raises(config.OptionsConfigError, match=message):
        _parse(expiries=raw)


def test_a_list_of_dates_still_works_and_has_no_rule() -> None:
    parsed = _parse(expiries=["2026-12-01T13:00:00Z"])
    assert parsed.expiry_rule is None
    assert parsed.expiries_at(_FRI_0330) == parsed.expiries == (1796130000,)


def test_no_expiries_written_is_weekly_and_none_winds_down() -> None:
    """[DEFAULTS] A book with no expiries used to sit idle without saying why."""
    section = _section()
    section.pop("expiries")
    absent = config.parse({"options": section})
    assert absent is not None and absent.expiry_rule == config.ExpiryRule(2, 0)
    assert _parse(expiries=[]).expiry_rule == config.ExpiryRule(2, 0)
    for word in ("none", "None", " NONE "):
        winding = _parse(expiries=word)
        assert winding.expiry_rule is None and winding.expiries_at(_FRI_0330) == ()


def test_no_strikes_written_means_calls_and_puts() -> None:
    """[DEFAULTS] Both sides, out of the money, when neither list is written."""
    section = _section()
    del section["call_strikes_pct"], section["put_strikes_pct"]
    parsed = config.parse({"options": section})
    assert parsed is not None
    assert parsed.call_strikes_pct == config.DEFAULT_CALL_STRIKES_PCT == (110, 120)
    assert parsed.put_strikes_pct == config.DEFAULT_PUT_STRIKES_PCT == (90, 80)


def test_a_side_written_alone_keeps_the_other_off() -> None:
    """An existing grid gains no puts (or calls) nobody chose."""
    calls_only = _section()
    del calls_only["put_strikes_pct"]
    assert config.parse({"options": calls_only}).put_strikes_pct == ()
    puts_only = _section()
    del puts_only["call_strikes_pct"]
    assert config.parse({"options": puts_only}).call_strikes_pct == ()
    assert _parse(call_strikes_pct=[], put_strikes_pct=[]).call_strikes_pct == ()
    # [review] A list written null is written: empty, as before, not the defaults.
    nulls = _parse(call_strikes_pct=None, put_strikes_pct=None)
    assert (nulls.call_strikes_pct, nulls.put_strikes_pct) == ((), ())
    null_calls = _section(call_strikes_pct=None)
    del null_calls["put_strikes_pct"]
    assert config.parse({"options": null_calls}).put_strikes_pct == ()


def test_the_example_config_writes_both_sides() -> None:
    from pathlib import Path

    yaml = pytest.importorskip("yaml")
    example = Path(__file__).resolve().parents[4] / "config.example.yaml"
    section = yaml.safe_load(example.read_text(encoding="utf-8"))["options"]
    assert section["call_strikes_pct"] == list(config.DEFAULT_CALL_STRIKES_PCT)
    assert section["put_strikes_pct"] == list(config.DEFAULT_PUT_STRIKES_PCT)


# -- [LADDER] options.contract_xch: auto --------------------------------------------

LADDER = tuple(size * config.XCH_MOJOS for size in config.LADDER_XCH)


def _caps(xch, contracts=config.UNLIMITED, per_expiry=config.UNLIMITED) -> config.Limits:
    """Limits with ``xch`` XCH lockable (or UNSET / UNLIMITED) and the two counts."""
    locked = xch if xch in (config.UNSET, config.UNLIMITED) else int(xch * config.XCH_MOJOS)
    return config.Limits(
        max_locked_xch=locked,
        max_locked_quote=config.UNSET,
        max_contracts=contracts,
        max_contracts_per_expiry=per_expiry,
        max_fee_mojos=0,
    )


@pytest.mark.parametrize(
    ("limits", "calls", "expiries", "ladder"),
    [
        # Two strikes on two Fridays: four calls a size.
        (_caps(4, 4, 2), 2, 2, ((1, 4),)),
        (_caps(13.99, 8, 4), 2, 2, ((1, 4),)),
        (_caps(14, 8, 4), 2, 2, ((1, 4), (10, 1))),
        (_caps(44, 8, 4), 2, 2, ((1, 4), (10, 4))),
        (_caps(444, 12, 6), 2, 2, ((1, 4), (10, 4), (100, 4))),
        # The counts cover two sizes: the cap's room for a third is not used.
        (_caps(444, 8, 4), 2, 2, ((1, 4), (10, 4))),
        (_caps(444, config.UNLIMITED, 4), 2, 2, ((1, 4), (10, 4))),
        # The trading PC's limits on 2026-11-24: one 1 XCH call fits.
        (_caps(1.0, 2, 2), 2, 2, ((1, 1),)),
        # No count caps: as far as the cap goes.
        (_caps(1000), 2, 2, ((1, 4), (10, 4), (100, 4))),
        # Nothing to size the ladder from: 1 XCH only.
        (_caps(config.UNLIMITED), 2, 2, ((1, 4),)),
        (_caps(config.UNLIMITED, 3, 2), 2, 2, ((1, 3),)),
        # Nothing minted at all.
        (_caps(config.UNSET), 2, 2, ()),
        (_caps(100, config.UNSET, 2), 2, 2, ()),
        (_caps(1000), 0, 2, ()),
        (_caps(1000), 2, 0, ()),
        (_caps(0.5, 4, 2), 2, 2, ()),
        # Bounded, whatever the cap.
        (_caps(10**12), 1, 1, tuple((size, 1) for size in config.LADDER_XCH)),
    ],
)
def test_the_ladder_fills_each_size_before_the_next(limits, calls, expiries, ladder) -> None:
    """[LADDER] 1 XCH on every strike and date, then 10 XCH, as far as the limits go."""
    assert config.call_ladder(limits, calls, expiries) == ladder


def test_puts_take_their_share_of_the_counts() -> None:
    """[LADDER] Two calls and two puts a Friday: the 1 XCH grid alone is eight contracts."""
    assert config.call_ladder(_caps(44, 8, 4), 2, 2, put_strikes=2) == ((1, 4),)
    assert config.call_ladder(_caps(44, 16, 8), 2, 2, put_strikes=2) == ((1, 4), (10, 4))
    # Room for one more contract a Friday at 10 XCH: it goes to a call here,
    # and the planner gives it to whichever is nearer the money.
    assert config.call_ladder(_caps(44, 10, 5), 2, 2, put_strikes=2) == ((1, 4), (10, 2))


def test_the_ladder_says_when_puts_share_the_counts() -> None:
    """[review #261] Calls are counted first, but the planner mints the strikes nearest
    the money first, calls or puts: where the counts cannot hold both, Settings and
    `status` say so."""
    assert not config.ladder_counts_shared(_caps(44, 16, 8), 2, 2, put_strikes=2)
    assert not config.ladder_counts_shared(_caps(44, 8, 4), 2, 2, put_strikes=2), (
        "the 1 XCH grid fits whole, and nothing is left for 10 XCH"
    )
    assert config.ladder_counts_shared(_caps(44, 10, 5), 2, 2, put_strikes=2)
    assert not config.ladder_counts_shared(_caps(44, 10, 5), 2, 2), "no puts"
    # One call strike and one put strike, room for one contract: counted as the call.
    assert config.call_ladder(_caps(10, 1, 1), 1, 1, put_strikes=1) == ((1, 1),)
    assert config.ladder_counts_shared(_caps(10, 1, 1), 1, 1, put_strikes=1)
    # The XCH cap, not the counts, stops the 10 XCH calls: nothing is shared.
    assert config.call_ladder(_caps(4, 16, 8), 2, 2, put_strikes=2) == ((1, 4),)
    assert not config.ladder_counts_shared(_caps(4, 16, 8), 2, 2, put_strikes=2)


def test_puts_with_an_unlimited_cap_take_room_only_at_the_smallest_size() -> None:
    """[review #261] The planner keeps a side with an unlimited cap at 1 XCH, so those
    puts leave Max contracts and Max per expiry to the larger calls."""
    unlimited = dataclasses.replace(_caps(44, 16, 8), max_locked_quote=config.UNLIMITED)
    assert config.call_ladder(unlimited, 2, 2, put_strikes=2) == ((1, 4), (10, 4))
    wider = dataclasses.replace(unlimited, max_locked_xch=144 * config.XCH_MOJOS)
    assert config.call_ladder(wider, 2, 2, put_strikes=2) == ((1, 4), (10, 4), (100, 1))
    capped = dataclasses.replace(wider, max_locked_quote=1000)
    assert config.call_ladder(capped, 2, 2, put_strikes=2) == ((1, 4), (10, 4))


@pytest.mark.parametrize("written", ["auto", " AUTO ", "Auto", None])
def test_a_size_written_auto_or_null_is_the_ladder(written) -> None:
    parsed = _parse(contract_xch=written)
    assert parsed.contract_auto is True
    assert parsed.sizes_mojos == LADDER
    assert parsed.contract_xch_mojos == config.XCH_MOJOS, "the smallest size"
    assert parsed.market.hedge_size_xch == 1.0, "the Dexie check is one 1 XCH contract"


def test_a_size_left_out_is_auto_too() -> None:
    """[LADDER] As an unwritten expiries is weekly: nothing more to set."""
    section = _section()
    del section["contract_xch"]
    parsed = config.parse({"options": section})
    assert parsed is not None and parsed.contract_auto is True
    assert parsed.sizes_mojos == LADDER


def test_a_written_size_is_kept_as_written() -> None:
    parsed = _parse(contract_xch=0.5)
    assert parsed.contract_auto is False
    assert parsed.contract_xch_mojos == config.XCH_MOJOS // 2
    assert parsed.sizes_mojos == (config.XCH_MOJOS // 2,), "one size, no ladder"
    assert _parse(contract_xch="20").contract_xch_mojos == 20 * config.XCH_MOJOS


def test_the_ladder_is_the_same_whatever_the_limits() -> None:
    """[LADDER] The limits decide how far up it is minted (quoting.plan), not which sizes
    exist: a contract of a size on the ladder is never retired because a cap moved."""
    for cap in (1, 40, 4000, "unlimited"):
        parsed = _parse(contract_xch="auto", limits={**_section()["limits"], "max_locked_xch": cap})
        assert parsed.sizes_mojos == LADDER


def test_a_malformed_size_says_auto_is_a_choice() -> None:
    with pytest.raises(config.OptionsConfigError, match="a number of XCH, or auto"):
        _parse(contract_xch="big")
    with pytest.raises(config.OptionsConfigError, match="must be positive"):
        _parse(contract_xch=0)


def test_the_example_config_sizes_its_contracts_by_the_ladder() -> None:
    from pathlib import Path

    yaml = pytest.importorskip("yaml")
    example = Path(__file__).resolve().parents[4] / "config.example.yaml"
    section = yaml.safe_load(example.read_text(encoding="utf-8"))["options"]
    assert section["contract_xch"] == "auto"


def test_the_same_expiry_written_twice_is_one_expiry() -> None:
    """[review #254] What the Settings preview counts, as the book does."""
    same = ["2026-12-01T13:00:00Z", "2026-12-01T14:00:00+01:00", 1796130000]
    assert config.distinct_expiries(same) == 1
    assert config.distinct_expiries([*same, "2026-12-08T13:00:00Z"]) == 2
    assert config.distinct_expiries([]) == 0
    # [review #261] Only those the book still mints for: later than now plus the stop window.
    stop_ends = 1796734800 - 3600  # 2026-12-08 12:00Z, an hour before the later date
    assert config.distinct_expiries([*same, "2026-12-08T13:00:00Z"], after=stop_ends) == 1
    assert config.distinct_expiries(same, after=stop_ends) == 0
    with pytest.raises(config.OptionsConfigError):
        config.distinct_expiries(["next friday"])
    assert _parse(contract_xch="auto", expiries=same).expiries == (1796130000,)


def test_the_quotable_expiries_leave_out_the_stop_window() -> None:
    parsed = _parse(expiries=[1796130000, 1796734800], stop_before_expiry_seconds=3600)
    assert parsed.quotable_expiries(1796130000 - 7200) == (1796130000, 1796734800)
    assert parsed.quotable_expiries(1796130000 - 3600) == (1796734800,)
    weekly = _parse(expiries="weekly", stop_before_expiry_seconds=3600)
    assert len(weekly.quotable_expiries(1796130000)) == 2, "a rule counts past the window"


def test_a_cap_too_large_to_count_is_refused_as_a_cap() -> None:
    """[review #254] 1e300 XCH is finite, but not in mojos: the book's own error."""
    limits = {**_section()["limits"], "max_locked_xch": 1e300}
    with pytest.raises(config.OptionsConfigError, match="max_locked_xch is too large"):
        _parse(limits=limits)
    limits = {**_section()["limits"], "max_locked_quote": "1e306"}
    with pytest.raises(config.OptionsConfigError, match="max_locked_quote is too large"):
        _parse(limits=limits)


def test_a_number_too_large_to_count_in_mojos_is_a_config_error() -> None:
    """[review #254] Never an OverflowError: the command line prints config errors,
    and a traceback is not one."""
    with pytest.raises(config.OptionsConfigError, match="contract_xch is too large"):
        _parse(contract_xch=1e300)
    with pytest.raises(config.OptionsConfigError, match="contract_xch must be positive"):
        _parse(contract_xch=-1e300)
    with pytest.raises(config.OptionsConfigError, match="target.xch is too large"):
        _parse(target={"xch": 1e300})
    with pytest.raises(config.OptionsConfigError, match="target.quote is too large"):
        _parse(target={"xch": 1, "quote": 1e306})
    # The largest sizes that do count still parse.
    assert _parse(contract_xch=1e6).contract_xch_mojos == 10**18


def test_the_off_peg_tolerance_defaults_to_three_percent_and_zero_is_strict() -> None:
    """[PEG] Left out, as on every install before it existed: 3%."""
    assert _parse().market.peg_tolerance_pct == config.DEFAULT_PEG_TOLERANCE_PCT == 3.0
    assert _parse(market={"peg_tolerance_pct": 0}).market.peg_tolerance_pct == 0.0
    assert _parse(market={"peg_tolerance_pct": 1.5}).market.peg_tolerance_pct == 1.5
    # [review #263] Blank is left out, as the Settings tab shows it: null, or an
    # empty string, as a blank limit is unset.
    for blank in (None, "", "  "):
        assert _parse(market={"peg_tolerance_pct": blank}).market.peg_tolerance_pct == 3.0


@pytest.mark.parametrize("name", ["wallet", "pricing", "limits", "market", "node", "splash"])
@pytest.mark.parametrize("raw", [[], False, 0, "", ["max_spread_pct", 10]])
def test_a_section_that_is_not_a_mapping_is_refused_even_an_empty_one(name, raw) -> None:
    """[review #263] `market: []` (or false, 0, '') was read as {}: the defaults, a
    strict 0 tolerance gone unseen. Only a section left out or null is empty."""
    with pytest.raises(config.OptionsConfigError, match=f"options.{name} must be a mapping"):
        _parse(**{name: raw})


@pytest.mark.parametrize("name", ["pricing", "limits", "market", "node", "splash"])
def test_a_section_left_blank_is_read_as_its_defaults(name) -> None:
    assert _parse(**{name: None}) == _parse(**{name: {}})


@pytest.mark.parametrize("raw", [-1, "wide", "%", True, float("nan")])
def test_a_bad_off_peg_tolerance_is_refused(raw) -> None:
    with pytest.raises(config.OptionsConfigError, match="peg_tolerance_pct"):
        _parse(market={"peg_tolerance_pct": raw})


@pytest.mark.parametrize(
    "where",
    ["wallet.port", "wallet.fingerprint", "chia.wallet_port", "expiries", "prometheus_port"],
)
def test_an_infinite_number_is_a_settings_problem_not_an_overflow(where) -> None:
    """[review #267] PyYAML reads .inf (or 1e999) as float('inf'), and int(inf)
    raises OverflowError, which the parser's (TypeError, ValueError) handlers
    let past every caller."""
    inf = float("inf")
    section = _section()
    root: dict = {"options": section, "chia": {"wallet_host": "localhost", "wallet_port": 9256}}
    if where == "wallet.port":
        section["wallet"] = dict(section["wallet"], port=inf)
    elif where == "wallet.fingerprint":
        section["wallet"] = dict(section["wallet"], fingerprint=inf)
    elif where == "chia.wallet_port":
        root["chia"]["wallet_port"] = inf
    elif where == "expiries":
        section["expiries"] = [inf]
    else:
        section["wallet"] = dict(section["wallet"], port=9256, share_trading_wallet=True,
                                 fingerprint=42, address="xch1" + "q" * 58)
        root["chia"]["wallet_fingerprint"] = 42
        root["monitoring"] = {"prometheus_port": inf}
    with pytest.raises(config.OptionsConfigError):
        config.parse(root)


def test_another_hosts_book_is_not_refused_over_the_trading_wallets_port() -> None:
    """[review #267] The trading wallet's port is read only for a book on the
    same host, as before: a remote book with a junk chia.wallet_port parses."""
    section = _section(wallet={"host": "10.0.0.9", "port": 9356, "cert_path": "c", "key_path": "k"})
    parsed = config.parse({"options": section,
                           "chia": {"wallet_host": "localhost", "wallet_port": "typo"}})
    assert parsed is not None
