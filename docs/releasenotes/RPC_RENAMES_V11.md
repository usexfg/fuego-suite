# RPC renames in v11

Draft for explorer and GUI operators. Only JSON field names, one nested type name and one HTTP route change. Behaviour, units and wire bytes of transactions and blocks do not change.

Names changed because PWR (Private Wealth Reserves) replaces SWF, AuntPoL replaces treasury, and the epoch fee counter is the AuntPoL fee counter (fees paid with the 0x1D tag).

## Route

| Old | New |
|-----|-----|
| `/get_treasury_info` | `/get_auntpol_info` |

## Fields

| Endpoint | Old field | New field |
|----------|-----------|-----------|
| `/get_fee_pool_info` | `treasury_balance` | `auntpol_balance` |
| `/get_fee_pool_info` | `current_epoch_swap_fees` | `current_epoch_auntpol_fees` |
| `/get_epoch_history` (each epoch) | `swap_fees_collected` | `auntpol_fees_collected` |
| `/get_auntpol_info` | `treasury_balance` | `auntpol_balance` |
| `/get_auntpol_info` | `treasury_counter_xfg` | `auntpol_hearth_counter_xfg` |
| `/get_auntpol_info` | `treasury_heat_reserve` | `auntpol_hearth_heat_reserve` |
| `/get_auntpol_info` | `swf_burned_xfg_pending_heat` | `pwr_burned_xfg_pending_heat` |
| `/heat_metrics` | `treasury_balance` | `auntpol_balance` |
| `/heat_metrics` | `treasury_counter_xfg` | `auntpol_hearth_counter_xfg` |
| `/heat_metrics` | `swf_burned_xfg_pending_heat` | `pwr_burned_xfg_pending_heat` |
| `/heat_metrics` | `epoch_swap_fees` | `epoch_auntpol_fees` |
| `/heat_metrics` | `vault_heat_swf` | `vault_heat_pwr` |
| `/amm_pool_info` | `epoch_swap_fees` | `epoch_auntpol_fees` |
| public audit balances | `swf_xfg_permanently_retired_total` | `pwr_xfg_permanently_retired_total` |
| public audit balances | `treasury_accounts` (object) | `auntpol_accounts` |
| public audit balances | `swf_accounts` (object) | `pwr_accounts` |
| public audit balances, inside `pwr_accounts` | `vault_swf_xfg` | `vault_pwr_xfg` |
| public audit balances, inside `pwr_accounts` | `vault_swf_heat` | `vault_pwr_heat` |
| network summary | `treasury` (object, the `/get_auntpol_info` response) | `auntpol` |

The member names inside `auntpol_accounts` (`legacy_counter_xfg`, `pending_xfg`, `heat_reserve`, `bonus_vault_counter_heat`, `vault_general_*`, `vault_lp_reserve_*`) and inside `pwr_accounts` (`collateral_pending_xfg`, `heat_counter`) are unchanged.

## Other visible strings

- Vault partition name in daemon logs: `SWF` -> `PWR`.
- Daemon `status` output: `SWF Balance (XFG)` -> `PWR Balance (XFG)`, `AuntPoL HEAT Reserve` -> `AuntPoLHearth HEAT Reserve`.

## Not renamed

Field names that already describe something else (`fee_pool_balance`, `bonus_vault_balance`, `cd_yield_*`, `swap_*` fields of the swap RPCs) are unchanged.
