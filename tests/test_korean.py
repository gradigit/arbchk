import json
import unittest
from unittest.mock import Mock

from arbitrage_checker.korean import (
    BITHUMB_ASSET_STATUS,
    COINONE_CURRENCIES,
    DIGITAL_X_CURRENCIES,
    GOPAX_ASSETS,
    KOREAN_FUNDING_VENUES,
    fetch_korean_funding,
)


class KoreanFundingTest(unittest.TestCase):
    def fetch(self, venue, payload, asset="TOKEN", currency_id=None):
        exchange = Mock(id=venue, timeout=2500)
        exchange.currencies = {asset: {"id": currency_id}} if currency_id else {}
        response = exchange.session.get.return_value
        response.json.return_value = payload
        returned_response, funding = fetch_korean_funding(exchange, asset)
        self.assertIs(returned_response, response)
        response.raise_for_status.assert_called_once_with()
        json.dumps(funding, allow_nan=False)
        return exchange.session.get, funding

    def test_bithumb_flags_are_asset_level_and_use_native_asset_id(self):
        request, funding = self.fetch("bithumb", {
            "status": "0000",
            "data": {"NATIVE": {"deposit_status": 0, "withdrawal_status": 1}},
        }, currency_id="native")
        request.assert_called_once_with(BITHUMB_ASSET_STATUS, timeout=2.5)
        self.assertEqual(funding, {"deposit": False, "withdrawal": True, "networks": []})

    def test_coinone_reports_status_and_minimum_without_inferring_network(self):
        request, funding = self.fetch("coinone", {
            "result": "success", "error_code": "0",
            "currencies": [{"symbol": "TOKEN", "deposit_status": "normal", "withdraw_status": "suspended",
                            "withdrawal_min_amount": "0.02800000000000000001"}],
        })
        request.assert_called_once_with(COINONE_CURRENCIES, timeout=2.5)
        self.assertIs(funding["deposit"], True)
        self.assertIs(funding["withdrawal"], False)
        self.assertEqual(funding["withdrawal_minimum"], "0.02800000000000000001")
        self.assertEqual(funding["networks"], [])

    def test_korbit_keeps_networks_independent_of_deprecated_flags(self):
        request, funding = self.fetch("korbit", {
            "success": True,
            "data": [{"name": "token", "defaultNetwork": "TRX", "depositStatus": "launched",
                      "withdrawalStatus": "launched", "networkList": [
                          {"name": "TRX", "fullName": "Tron", "depositStatus": "launched",
                           "withdrawalStatus": "stopped", "withdrawalMinAmount": "NaN"},
                          {"name": "ETH", "fullName": "Ethereum", "depositStatus": "stopped",
                           "withdrawalStatus": "new-status", "withdrawalMinAmount": "0.1",
                           "contractAddress": "example-contract"},
                      ]}],
        })
        request.assert_called_once_with(DIGITAL_X_CURRENCIES, timeout=2.5)
        self.assertIsNone(funding["deposit"])
        self.assertIsNone(funding["withdrawal"])
        self.assertEqual(funding["default_network"], "TRX")
        tron, ethereum = funding["networks"]
        self.assertEqual((tron["deposit"], tron["withdrawal"], tron["withdrawal_minimum"]), (True, False, None))
        self.assertEqual((ethereum["deposit"], ethereum["withdrawal"]), (False, None))
        self.assertEqual(ethereum["contract_address"], "example-contract")

    def test_missing_asset_stays_unknown(self):
        _, funding = self.fetch("coinone", {"result": "success", "error_code": "0", "currencies": []})
        self.assertIsNone(funding["deposit"])
        self.assertIsNone(funding["withdrawal"])
        self.assertEqual(funding["networks"], [])

    def test_catalog_error_is_not_reported_as_unknown_asset(self):
        with self.assertRaisesRegex(ValueError, "request failed"):
            self.fetch("coinone", {"result": "error", "error_code": "4", "currencies": []})

    def test_gopax_network_does_not_imply_transfer_availability(self):
        request, funding = self.fetch("gopax", [{"id": "TOKEN", "networkName": "Tron", "withdrawalAmountMin": 3}])
        request.assert_called_once_with(GOPAX_ASSETS, timeout=2.5)
        self.assertIsNone(funding["deposit"])
        self.assertIsNone(funding["withdrawal"])
        self.assertEqual(funding["networks"], [
            {"network": "Tron", "deposit": None, "withdrawal": None, "withdrawal_minimum": "3"},
        ])

    def test_no_upbit_funding_request_without_a_public_endpoint(self):
        self.assertNotIn("upbit", KOREAN_FUNDING_VENUES)


if __name__ == "__main__":
    unittest.main()
