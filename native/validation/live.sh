#!/usr/bin/env bash
# One JSON line per native surface. Run from the repo root:
# bash native/validation/live.sh [path/to/arb-check] [surface ...]
set -eo pipefail
script_dir=$(cd "$(dirname "$0")" && pwd)
binary_args=()
if [[ ${1:-} == */* || ${1:-} == arb-check || -f ${1:-} ]]; then
  binary_args+=("$1")
  shift
fi
bin=$(python3 "$script_dir/live_binary.py" "${binary_args[@]}")
command -v jq >/dev/null
# Keep each operator sequential even when it has spot and multiple derivatives surfaces.
selected=$(jq -cn --args '$ARGS.positional' "$@")
groups=$("$bin" venues --preset all --json | jq -er --argjson ids "$selected" '
  if (($ids - [.venues[] | .id])|length) > 0 then error("unknown surface") else
    [.venues[] | select(.id as $id | ($ids|length) == 0 or ($ids|index($id)) != null)]
    | group_by(.operator)[] | map(.id) | join(" ") end
')

sample() {
  local id=$1 asset=BTC quote= status=0 report
  local -a filters=()
  case "$id" in
    upbit|bithumb|coinone|digitalx|gopax) quote=KRW ;;
    bitflyer|bitbank|gmocoin|okj|zaif|coincheck) quote=JPY ;;
    bitstamp|coinbase|kraken|gemini|bitfinex|deribit) quote=USD ;;
    woox) quote=USDT ;;
    btcmarkets|independentreserve) quote=AUD ;;
    luno|valr) quote=ZAR ;;
    indodax|tokocrypto) quote=IDR ;;
    binancetr) quote=TRY ;;
    bitso) quote=MXN ;;
    foxbit) quote=BRL ;;
    buda) quote=CLP ;;
    hyperliquidspot) asset=UBTC ;;
    hyperliquidbuilders) asset=XYZ100 ;;
  esac
  if [[ -n "$quote" ]]; then filters=(--quote "$quote"); fi
  report=$("$bin" scan "$asset" --venues "$id" "${filters[@]}" --size 0.001 \
    --max-markets 1 --tape 2 --jobs 1 --timeout 10 --no-transfers --json 2>&1) || status=$?
  if ! jq -e --arg id "$id" '.venues[0].venue == $id' <<< "$report" >/dev/null || [[ -z "$report" ]]; then
    jq -cn --arg id "$id" --arg asset "$asset" --arg err "${report:0:1024}" --argjson rc "$status" \
      '{venue:$id, asset:$asset, exit_code:$rc, listed:null, errors:[("CLI report unavailable: "+$err)]}'
    return
  fi
  jq -c --argjson rc "$status" -f "$script_dir/surface.jq" <<< "$report"
}
group() {
  local id cooling= row
  local -a ids
  read -r -a ids <<< "$1"
  for id in "${ids[@]}"; do
    if [[ -n "$cooling" ]]; then
      jq -cn --arg id "$id" --arg prior "$cooling" \
        '{venue:$id,exit_code:null,listed:null,matching_listings:0,product:null,bids:0,asks:0,trades:0,
          oldest_observation_age_ms:null,http_age_at_receive_ms:null,quality:null,duration_ms:null,
          errors:[("untested: operator cooldown observed on "+$prior)]}'
      continue
    fi
    row=$(sample "$id")
    echo "$row"
    if jq -e 'any(.errors[]?; test("HTTP (418|429)([^0-9]|$)|cooldown";"i"))' <<< "$row" >/dev/null; then
      cooling=$id
    fi
  done
}
# Buffer at most three operator streams. Reading their pipes in order keeps
# every JSON line intact and avoids retaining temporary files.
batch() {
  local rows
  rows=$(cat <(group "$1") <(group "$2") <(group "$3"))
  local expected
  expected=$(wc -w <<< "$*")
  jq -ecs --argjson expected "$expected" '
    if length == $expected and ([.[].venue] | unique | length) == $expected
    then .[] else error("incomplete validation batch") end
  ' <<< "$rows"
}
pending=()
while IFS= read -r operators; do
  pending+=("$operators")
  if (( ${#pending[@]} == 3 )); then
    batch "${pending[@]}"
    pending=()
  fi
done <<< "$groups"
if (( ${#pending[@]} )); then
  batch "${pending[0]}" "${pending[1]:-}" ""
fi
