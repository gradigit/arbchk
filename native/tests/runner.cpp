#include <exception>
#include <iostream>
#include <map>
#include <string>

void test_transport();
void test_pricing();
void test_book_side();
void test_conversion();
void test_western();
void test_asian();
void test_korean();
void test_global_a();
void test_global_b();
void test_global_c();
void test_extra_a();
void test_extra_b();
void test_extra_c();
void test_funding();
void test_universe();
void test_stream();
void test_scanner();
void test_display();
void test_watch();
void test_kraken_l2();
void test_coinbase_l2();
void test_quotes();
void test_regional();
void test_carry();
void test_live();
void test_live_pricing();
void test_live_output();
void test_live_queue();
void test_ladder();
void test_contract_violation();
void test_tui_view();
void test_evidence();
void test_archive_parts();
void test_observe();
void test_transfer();
void test_route_research();
void test_capacity();
void test_mixed_capacity();
void test_size_closure();
void test_account_limits();
void test_fee_profile();
void test_research_store();
void test_desk_decision();
void test_tui_catalog();
void test_tui_chat();
void test_tui_routes();
void test_opportunity();
void test_tui_opportunities();
void test_tui_screener();
void test_schema();
void test_fee_defaults();
void test_keys();
void test_signing();
void test_pnl();
void test_funding_basket();
void test_portfolio();
void test_options();
void test_wire();
void test_wire_korea_ab();
void test_wire_korea_cd();
void test_wire_binance();
void test_wire_fast();
void test_mcp();
void test_brief();
void test_cli();
void test_uring_server();
void test_daemon();
void test_ws_client();
void test_wire_okx_bybit();
void test_wire_bitget_gate();
void test_wire_kucoin_htx();
void test_wire_mexc();
void test_wire_cryptocom_bitfinex();
void test_wire_bingx_xt();
void test_wire_regionals();
void test_wire_lbank_bitstamp();

int main(int argc, char **argv) {
    const std::map<std::string, void (*)()> tests = {
        {"transport", test_transport},   {"pricing", test_pricing},
        {"conversion", test_conversion}, {"western", test_western},
        {"asian", test_asian},           {"korean", test_korean},
        {"global_a", test_global_a},     {"global_b", test_global_b},
        {"global_c", test_global_c},     {"extra_a", test_extra_a},
        {"extra_b", test_extra_b},       {"extra_c", test_extra_c},
        {"funding", test_funding},       {"universe", test_universe},
        {"stream", test_stream},         {"scanner", test_scanner},
        {"display", test_display},       {"watch", test_watch},
        {"kraken_l2", test_kraken_l2},   {"coinbase_l2", test_coinbase_l2},
        {"quotes", test_quotes},         {"regional", test_regional},
        {"carry", test_carry},
        {"live", test_live},             {"live_pricing", test_live_pricing},
        {"live_output", test_live_output}, {"live_queue", test_live_queue}, {"ladder", test_ladder}, {"contract_violation", test_contract_violation}, {"book_side", test_book_side},
        {"tui_view", test_tui_view},
        {"evidence", test_evidence}, {"archive_parts", test_archive_parts}, {"observe", test_observe},
        {"transfer", test_transfer}, {"route_research", test_route_research},
        {"capacity", test_capacity}, {"fee_profile", test_fee_profile},
        {"mixed_capacity", test_mixed_capacity}, {"size_closure", test_size_closure},
        {"account_limits", test_account_limits},
        {"research_store", test_research_store}, {"desk_decision", test_desk_decision}, {"tui_catalog", test_tui_catalog},
        {"tui_chat", test_tui_chat}, {"tui_routes", test_tui_routes},
        {"opportunity", test_opportunity}, {"tui_opportunities", test_tui_opportunities},
        {"tui_screener", test_tui_screener},
        {"schema", test_schema},
        {"fee_defaults", test_fee_defaults},
        {"keys", test_keys},
        {"signing", test_signing},
        {"pnl", test_pnl},
        {"funding_basket", test_funding_basket},
        {"portfolio", test_portfolio},
        {"options", test_options},
        {"wire", test_wire},
        {"wire_korea_ab", test_wire_korea_ab},
        {"wire_korea_cd", test_wire_korea_cd},
        {"wire_binance", test_wire_binance}, {"wire_fast", test_wire_fast}, {"mcp", test_mcp}, {"brief", test_brief}, {"cli", test_cli},
        {"uring_server", test_uring_server}, {"daemon", test_daemon}, {"ws_client", test_ws_client},
        {"wire_okx_bybit", test_wire_okx_bybit},
        {"wire_bitget_gate", test_wire_bitget_gate},
        {"wire_kucoin_htx", test_wire_kucoin_htx},
        {"wire_mexc", test_wire_mexc},
        {"wire_cryptocom_bitfinex", test_wire_cryptocom_bitfinex},
        {"wire_bingx_xt", test_wire_bingx_xt},
        {"wire_regionals", test_wire_regionals},
        {"wire_lbank_bitstamp", test_wire_lbank_bitstamp},
    };
    if (argc != 2 || !tests.contains(argv[1]))
        return 2;
    try {
        tests.at(argv[1])();
    } catch (const std::exception &e) {
        std::cerr << argv[1] << ": " << e.what() << "\n";
        return 1;
    }
    return 0;
}
