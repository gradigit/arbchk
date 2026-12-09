"""Public transfer metadata for Korean exchanges with documented endpoints."""

from decimal import Decimal, InvalidOperation


BITHUMB_ASSET_STATUS = "https://api.bithumb.com/public/assetsstatus/ALL"
COINONE_CURRENCIES = "https://api.coinone.co.kr/public/v2/currencies"
DIGITAL_X_CURRENCIES = "https://api.digitalx.miraeasset.com/v2/currencies"
GOPAX_ASSETS = "https://api.gopax.co.kr/assets"

COINONE_STATUS = {"normal": True, "suspended": False}
DIGITAL_X_STATUS = {"launched": True, "stopped": False}


def text(value):
    return value if isinstance(value, str) and value else None


def amount_text(value):
    if type(value) not in (str, int, float):
        return None
    try:
        amount = Decimal(str(value))
    except InvalidOperation:
        return None
    return str(value) if amount.is_finite() and amount >= 0 else None


def find_asset(rows, key, asset_id):
    if not isinstance(rows, list):
        raise ValueError("invalid asset catalog")
    for row in rows:
        if isinstance(row, dict) and isinstance(row.get(key), str):
            if row[key].casefold() == asset_id.casefold():
                return row
    return {}


def parse_bithumb(payload, asset_id):
    if not isinstance(payload, dict) or payload.get("status") != "0000":
        raise ValueError("Bithumb asset status request failed")
    assets = payload["data"]
    if not isinstance(assets, dict):
        raise ValueError("invalid Bithumb asset catalog")
    asset = assets.get(asset_id.upper(), {})
    if not isinstance(asset, dict):
        raise ValueError("invalid Bithumb asset status")
    deposit, withdrawal = asset.get("deposit_status"), asset.get("withdrawal_status")
    return {
        "deposit": bool(deposit) if type(deposit) is int and deposit in (0, 1) else None,
        "withdrawal": bool(withdrawal) if type(withdrawal) is int and withdrawal in (0, 1) else None,
        "networks": [],
    }


def parse_coinone(payload, asset_id):
    if not isinstance(payload, dict) or payload.get("result") != "success" or payload.get("error_code") != "0":
        raise ValueError("Coinone currencies request failed")
    asset = find_asset(payload["currencies"], "symbol", asset_id)
    return {
        "deposit": COINONE_STATUS.get(text(asset.get("deposit_status"))),
        "withdrawal": COINONE_STATUS.get(text(asset.get("withdraw_status"))),
        "withdrawal_minimum": amount_text(asset.get("withdrawal_min_amount")),
        "networks": [],
    }


def parse_digital_x(payload, asset_id):
    if not isinstance(payload, dict) or payload.get("success") is not True:
        raise ValueError("Digital X currencies request failed")
    asset = find_asset(payload["data"], "name", asset_id)
    networks = asset.get("networkList")
    if networks is None:
        networks = []
    if not isinstance(networks, list):
        raise ValueError("invalid Digital X network catalog")
    return {
        # These deprecated asset-wide flags describe a default network and can
        # conflict with the individual routes. Keep them out of the result.
        "deposit": None,
        "withdrawal": None,
        "default_network": text(asset.get("defaultNetwork")),
        "networks": [
            {
                "network": row["name"],
                "display_name": text(row.get("fullName")),
                "deposit": DIGITAL_X_STATUS.get(text(row.get("depositStatus"))),
                "withdrawal": DIGITAL_X_STATUS.get(text(row.get("withdrawalStatus"))),
                "withdrawal_minimum": amount_text(row.get("withdrawalMinAmount")),
                "contract_address": text(row.get("contractAddress")),
            }
            for row in networks
            if isinstance(row, dict) and text(row.get("name")) is not None
        ],
    }


def parse_gopax(payload, asset_id):
    asset = find_asset(payload, "id", asset_id)
    minimum = amount_text(asset.get("withdrawalAmountMin"))
    name = text(asset.get("networkName"))
    networks = []
    if name is not None:
        networks.append({
            "network": name, "deposit": None, "withdrawal": None, "withdrawal_minimum": minimum,
        })
    return {"deposit": None, "withdrawal": None, "networks": networks, "withdrawal_minimum": minimum}


FUNDING_SOURCES = {
    "bithumb": (BITHUMB_ASSET_STATUS, parse_bithumb),
    "coinone": (COINONE_CURRENCIES, parse_coinone),
    "korbit": (DIGITAL_X_CURRENCIES, parse_digital_x),
    "gopax": (GOPAX_ASSETS, parse_gopax),
}
KOREAN_FUNDING_VENUES = frozenset(FUNDING_SOURCES)


def fetch_korean_funding(exchange, asset):
    """Return the source response and public funding fields for one ticker."""
    url, parse = FUNDING_SOURCES[exchange.id]
    currencies = exchange.currencies if isinstance(exchange.currencies, dict) else {}
    currency = currencies.get(asset)
    currency_id = text(currency.get("id")) if isinstance(currency, dict) else None
    response = exchange.session.get(url, timeout=exchange.timeout / 1000)
    response.raise_for_status()
    return response, parse(response.json(), currency_id or asset)
