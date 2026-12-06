# Data use and privacy

The repository distributes software and synthetic examples. It does not grant permission to access, aggregate, store, redistribute or commercialize a venue's data.

1. Check the terms applicable to each selected venue, product, jurisdiction and use. The adapter inventory includes documentation URLs. Public access or a lack of API keys does not establish redistribution rights.
2. Restrict scope with explicit venue IDs and, when suitable, a local JSON allowlist. The opt-in setting enables market requests for that process, including any configured fee, FX or transfer lookups. It does not check contractual permission. Review the selected workspace and applicable endpoint scope before starting. Never put exchange credentials in configuration or prompts.
3. Keep downloaded books, trade prints, derived signals, screenshots, fees, account evidence, identity files and archives in protected local storage outside the checkout. Workspace and observation state may persist between runs. Use a separate OS profile or dedicated XDG_CONFIG_HOME and XDG_STATE_HOME for sensitive work.
4. Review rights separately before forwarding material to an agent, provider, customer or public channel. Use fictitious data for shared examples, issue reports, tests and demonstrations. The provider launch path is disabled in this distribution. A separate agent running commands can still transmit whatever it receives.

For example, [OKX API Agreement §9.4](https://www.okx.com/help/okx-api-agreement) addresses public-endpoint redistribution and analytics. [Coinbase market data terms](https://www.coinbase.com/legal/market_data) address downstream distribution and AI use. [Bitstamp](https://www.bitstamp.net/api/#commercial-use-of-bitstamps-exchange-data) describes commercial licensing. These links are examples, not an exhaustive rights inventory. Check current terms and obtain the necessary written permissions before use.

## Endpoint scope

Native WebSocket handshakes reject HTTP redirects, including redirects to the same origin or to an unencrypted connection. A changed endpoint requires a reviewed adapter update. Native REST requests also reject redirects. The optional Python compatibility client can follow redirects. A venue allowlist selects adapters and does not enforce network destinations.

Some venues document separate domains by matching engine. [Binance TR](https://www.binance.tr/apidocs/) and [Tokocrypto](https://www.tokocrypto.com/apidocs/) document 2meta.app REST origins for type 3 symbols. [Tokocrypto's migration notice](https://support.tokocrypto.com/hc/en-us/articles/41130494741389-API-Integration-Alert-IDR-Migration-Impacting-31-Trading-Pairs) also names the corresponding stream. Include those domains in an outbound policy only if those feeds are intended.

Coinone acquisition uses the documented currency endpoint for asset-level status. It leaves the transfer network unresolved when no independent chain evidence is available. Asset-wide deposits or withdrawals do not prove that a particular token and network can settle a route.
