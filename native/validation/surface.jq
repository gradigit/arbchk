. as $r | .venues[0] as $v | $v.markets[0] as $m | $m.book as $b
    | [$b.requested_at_ms,$b.http_time_ms,$b.exchange_time_ms,$b.received_at_ms] | map(numbers) as $clocks
    | {venue:$v.venue, asset:$r.asset, exit_code:$rc, listed:$v.listed,
       matching_listings:($v.listings|length), product:$m.id, type:$m.type, quote:$m.quote,
       bids:($b.bids|length), asks:($b.asks|length), trades:($m.tape|length),
       oldest_observation_age_ms:(if ($clocks|length)>0 then $r.as_of_ms-($clocks|min) else null end),
       clock_in_future:(if ($clocks|length)>0 then ($clocks|max)>$r.as_of_ms else null end),
       http_age_at_receive_ms:(if $b.http_time_ms then $b.received_at_ms-$b.http_time_ms else null end),
       exchange_age_at_receive_ms:(if $b.exchange_time_ms then $b.received_at_ms-$b.exchange_time_ms else null end),
       trade_age_ms:(if $m.tape[0].time_ms then $r.as_of_ms-$m.tape[0].time_ms else null end),
       quality:($r.book_quality[0].quality // null), duration_ms:$r.timing_ms.total, as_of_ms:$r.as_of_ms,
       errors:([$v.errors[]?, $m.errors[]?]|map(.step+" "+.message))}
