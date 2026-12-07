# Seeds

Utility to generate the seeds.txt list that is compiled into the client
(see [src/chainparamsseeds.h](/src/chainparamsseeds.h) and other utilities in [contrib/seeds](/contrib/seeds)).

Before generating seeds for a release:

- Ensure `REQUIRED_SERVICE_FLAGS` in `makeseeds.py` matches `SeedsServiceFlags()`
  in `src/protocol.h`, as those are the services with which fixed seeds are added
  to addrman.
- Update `PATTERN_AGENT` in `makeseeds.py` to include new Bitcoin Core release
  versions (and remove EOL versions if desired); this restricts fixed seeds to
  known Bitcoin Core user agents.
- Update `MIN_BLOCKS` in `makeseeds.py` (for mainnet) and the `-m`/`--minblocks`
  arguments below (for signet, testnet3, and testnet4) to roughly the block
  height from 30 days ago on each network, filtering out nodes that have fallen
  behind the chain tip.

The seeds compiled into the release are created from achow101's DNS seed,
willcl-ark's crawler, and community-generated ASmap data. Keep each source dump
in a separate file so `makeseeds.py` can report per-source counts and warn if a
source is empty or stale. Run the following commands from the `/contrib/seeds`
directory:

```
curl https://mainnet.achownodes.org/seeds.txt.gz | gzip -dc > seeds_main_achow.txt
curl https://bitcoin.fish.foo/seeds.txt.gz | gzip -dc > seeds_main_fish.txt
curl https://signet.achownodes.org/seeds.txt.gz | gzip -dc > seeds_signet_achow.txt
curl https://signet.bitcoin.fish.foo/seeds.txt.gz | gzip -dc > seeds_signet_fish.txt
curl https://testnet.achownodes.org/seeds.txt.gz | gzip -dc > seeds_test.txt
curl https://testnet4.achownodes.org/seeds.txt.gz | gzip -dc > seeds_testnet4.txt
curl https://raw.githubusercontent.com/bitcoin-core/asmap-data/main/latest_asmap.dat > asmap-filled.dat
python3 makeseeds.py -a asmap-filled.dat -s seeds_main_achow.txt seeds_main_fish.txt > nodes_main.txt
python3 makeseeds.py -a asmap-filled.dat -s seeds_signet_achow.txt seeds_signet_fish.txt -m 266000 > nodes_signet.txt
python3 makeseeds.py -a asmap-filled.dat -s seeds_test.txt -m 4650000 > nodes_test.txt
python3 makeseeds.py -a asmap-filled.dat -s seeds_testnet4.txt -m 100000 > nodes_testnet4.txt
python3 generate-seeds.py . > ../../src/chainparamsseeds.h
```
