#pragma once
#include "arb/pricing.hpp"

namespace arb {
enum class TransferAmount { debit, delivery };

// Return the reason a wallet observation cannot be used, or empty when current.
string transfer_observation_issue(const Json &funding, const string &venue, const string &asset,
                                  Millis evaluated_at_ms, Millis max_age_ms);

// Assess a single direct cash-flow leg from separate public wallet observations.
Json transfer_proof(const string &asset, const string &withdraw_venue, const string &deposit_venue,
                    const Json &withdraw_funding, const Json &deposit_funding, const mpq_class &amount,
                    Millis evaluated_at_ms, Millis max_age_ms, TransferAmount basis = TransferAmount::debit);

// Attach only reviewed chain and asset identities to venue-native network records.
void annotate_transfer_networks(Json &funding, const string &venue, const string &asset);
} // namespace arb
