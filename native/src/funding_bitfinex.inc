string bitfinex_url() {
    return "https://api-pub.bitfinex.com/v2/conf/"
           "pub:map:currency:sym,pub:map:tx:method,pub:info:tx:status";
}

void read_bitfinex(Json &result, const Json &body, const string &asset) {
    if (!body.is_array() || body.size() != 3)
        throw std::runtime_error("invalid Bitfinex wallet configuration");
    for (const auto &section : body) {
        if (!section.is_array())
            throw std::runtime_error("invalid Bitfinex wallet configuration section");
    }
    if (body[0].empty() || body[1].empty() || body[2].empty())
        throw std::runtime_error("incomplete Bitfinex wallet configuration");

    Json aliases = Json::object();
    for (const auto &row : body[0]) {
        if (!row.is_array() || row.size() != 2 || !row[0].is_string() || !row[1].is_string())
            throw std::runtime_error("invalid Bitfinex currency alias");
        string id = row[0].get<string>();
        if (id.empty() || row[1].get_ref<const string &>().empty() || aliases.contains(id))
            throw std::runtime_error("empty or duplicate Bitfinex currency alias");
        aliases[id] = upper(row[1].get<string>());
    }

    const auto flag = [](const Json &value) -> Json {
        if (value.is_number_integer() && value == 1)
            return true;
        if (value.is_number_integer() && value == 0)
            return false;
        return nullptr;
    };
    Json status_by_method = Json::object();
    for (const auto &row : body[2]) {
        if (!row.is_array() || row.size() < 3 || !row[0].is_string())
            throw std::runtime_error("invalid Bitfinex transfer status");
        string method = row[0].get<string>();
        if (method.empty() || status_by_method.contains(method))
            throw std::runtime_error("empty or duplicate Bitfinex transfer status");
        status_by_method[method] = {{"deposit", flag(row[1])}, {"withdrawal", flag(row[2])}};
    }

    Json networks = Json::array();
    Json seen_methods = Json::object();
    string matched_id;
    for (const auto &row : body[1]) {
        if (!row.is_array() || row.size() != 2 || !row[0].is_string() || !row[1].is_array() || row[1].empty())
            throw std::runtime_error("invalid Bitfinex transfer method mapping");
        string method = row[0].get<string>();
        if (method.empty() || seen_methods.contains(method))
            throw std::runtime_error("empty or duplicate Bitfinex transfer method");
        seen_methods[method] = true;
        bool method_matched = false;
        for (const auto &currency : row[1]) {
            if (!currency.is_string() || currency.get_ref<const string &>().empty())
                throw std::runtime_error("invalid Bitfinex transfer currency");
            const string &id = currency.get_ref<const string &>();
            if (aliases.value(id, id) != asset)
                continue;
            if (!matched_id.empty() && id != matched_id)
                throw std::runtime_error("ambiguous Bitfinex transfer currency");
            if (method_matched)
                throw std::runtime_error("duplicate Bitfinex transfer currency for method");
            method_matched = true;
            matched_id = id;
            Json network = {{"network", method}, {"deposit", nullptr}, {"withdrawal", nullptr}};
            if (status_by_method.contains(method))
                network.update(status_by_method.at(method));
            networks.push_back(std::move(network));
        }
    }
    if (networks.empty()) {
        result["status"] = "no_matching_record";
        return;
    }
    result["status"] = "reported";
    result["currency_id"] = matched_id;
    result["networks"] = std::move(networks);
}
