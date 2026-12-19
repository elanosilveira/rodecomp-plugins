# CashShop

Turn off **Disable the Cash Shop** in HideFeatures and restart the game. The page counter stays on one line, moving the arrows apart for large catalogs. Optional features default to off.

CashShop includes the tab and search features contributed by @erbrios in [PR #4](https://github.com/rodecomp/rodecomp-plugins/pull/4). Upgrading combines both plugins’ settings into one entry.

## Icon, balances and purchases

MoveIcon positions the shop button with IconX and IconY. Negative coordinates count from the right and bottom. ZeroSecondaryPoints displays zero for the secondary balance without changing it. BuyLimit defaults to 100. Only enable PreviewInShop or PreviewInTrader if the server sends the matching extended item lists.

## Tabs

Enable ManageTabs and list 1–10 distinct IDs in TabOrder. The first opens by default. The native order is 0–7 followed by 9. Use `[6, 0]` to show only Consumables and New, in that order.

| ID | Tab | ID | Tab |
|---|---|---|---|
| 0 | New | 5 | Scrolls |
| 1 | Popular | 6 | Consumables |
| 2 | Limited Sale | 7 | Other |
| 3 | Rental Equipment | 8 | Special promotions |
| 4 | Permanent Equipment | 9 | Account Limited |

Names, Tooltips and the three image lists are indexed by original ID, not display order. Leave entries blank to keep native resources. Names must fit 54 pixels (48 with ten tabs) and be representable in the client's code page. Use uncompressed bottom-up 56 × 31 RGB24 BMPs with a 40-byte information header. Relative paths start in the client directory. Check RoPluginHost.log for invalid settings or resources.

## Search

Press Enter or click the magnifying glass to search. Blank fields omit that criterion. Select a tab again to return to its full list. CaseInsensitiveSearch 1.1 or later supplies its Cash Shop comparison setting when enabled.

- GlobalClass or GlobalLevel extends global search to include active promotions and account-limited offers on separate pages. Hidden categories remain searchable. Ordinary results keep the first offer per item ID. Without either option, global name search covers tabs 0–7.
- TabSearch adds an All tabs / Current tab selector to the search bar. All tabs is the default. Current tab searches the last category you opened, even after a global search. TabClass and TabLevel apply only to Current tab.
- Class uses the client's equipment job codes and job names. Unknown and zero codes are excluded when a class is selected. This can exclude consumables and custom items.
- **Min Lv** shows items whose explicitly displayed minimum is at most the entered character level. It recognizes English `Requirement:` followed immediately by `Base Level N`, or `Level Requirement: N`, including the standard blue heading. Missing, unsupported or ambiguous requirements are excluded while filtering. For example, a displayed minimum of 130 matches 130 but not 129. Clear the field to see items with unknown requirements.

These filters describe client data, not permission to equip an item. They do not check maximum levels, scripts or server overrides. The server still enforces its rules.

