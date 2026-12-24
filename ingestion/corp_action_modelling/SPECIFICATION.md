# Folder specs

The goal of this folder is to explain how to encode corporate actions as `CorpAction` events. There
are no general rules: generalize from the examples below using common sense. Encode who economically
bought what, not the legal structure of the deal.

IMPORTANT: Also read the SPECIFICATION.md of every ancestor folder, up to the repository root.

In the examples, `<X>` is the id of the company X, dates and foreign keys to other tables are
omitted. All the events of a deal share the same `Event.id`. All the deals are `COMPLETED`,
`Event.state` is omitted too.

## Exxon buys Pioneer (2023)

An all-stock acquisition of a public company.

* Announced on 2023/oct/11 (`Event.date`), closed on 2024/may/03 (`Event.inforce_ts`).
* Each Pioneer share was converted into 2.3234 Exxon shares.
* Exxon paid 59.5 billion USD in shares and took over the debt of Pioneer. The real cost is 64.5
  billion: Exxon shareholders will also bear the interest on that debt.
* The price per share was 9% above the 30 days VWAP.

```
# Exxon
events {
  counterparty_id: <Pioneer>
  acquisition {
    side: BUYER
    stake: 1
    transaction_cost: 64.5e9
    compensation: STOCK_XCHNG
    share_exch_ratio: 2.3234
    premium_types: [SHARE]
    premium_ratio: [1.09]
  }
}
# Pioneer
events {
  counterparty_id: <Exxon>
  acquisition { side: TARGET }
}
```

* `Company.details` of Pioneer: a public company, then a private subsidiary of Exxon.
* The Pioneer stock is `NOT_ACTIVE` in `Security` and its ticker is `DELISTED`.

## Mars buys Kellanova (2024)

An all-cash acquisition of a public company by a private one.

* Announced on 2024/aug/14, closed on 2025/dec/11.
* Kellanova shareholders received 83.50 USD per share.
* Mars paid 29.3 billion USD in cash and took over the debt of Kellanova. The real cost is 35.9
  billion.
* The price per share was 44% above the 30 days VWAP. The real cost was 16.4 times the EBITDA.

```
# Mars
events {
  counterparty_id: <Kellanova>
  acquisition {
    side: BUYER
    stake: 1
    transaction_cost: 35.9e9
    compensation: ALL_CASH
    premium_types: [SHARE, EBITDA]
    premium_ratio: [1.44, 16.4]
  }
}
# Kellanova
events {
  counterparty_id: <Mars>
  acquisition { side: TARGET }
}
```

* Mars needs a row in the `Company` table even though it is private.
* Kellanova changes like Pioneer in the previous example.

## Lockheed Martin sells its IT business to Leidos (2016)

A Reverse Morris Trust: a sale structured as a spin-off followed by a merger to avoid taxes.

* Lockheed Martin (LMT) moved its IT business into a new subsidiary, Abacus.
* Abacus borrowed money to pay 1.8 billion USD to LMT. This is the cash part of the price: the debt
  ends up in Leidos.
* LMT shareholders could exchange each LMT share for 8.2136 Abacus shares (a split-off).
* Leidos absorbed Abacus: each Abacus share was converted into 1 Leidos share. This is the stock
  part of the price.
* Leidos paid its own shareholders a special dividend of 13.64 USD per share.

```
# Lockheed Martin
events {
  counterparty_id: <Abacus>
  spinoff { side: PARENT }
}
events {
  counterparty_id: <Leidos>
  acquisition { side: SELLER }
}
# Abacus
events {
  counterparty_id: <LMT>
  spinoff { side: CHILD type: SPLIT exch_ratio: 8.2136 }
}
events {
  counterparty_id: <Leidos>
  acquisition { side: TARGET }
}
# Leidos
events {
  counterparty_id: <Abacus>
  acquisition {
    side: BUYER
    stake: 1
    transaction_cost: 4.6e9
    cash_amount: 1.8e9
    compensation: MIXED_CASH_STOCK
    share_exch_ratio: 1
  }
}
events {
  distribution { distr_type: SPECIAL_DIVIDEND div_type: CASH amount: 13.64 }
}
```

`Company.details` of Abacus: a private subsidiary of LMT, then of Leidos.

## HPE sells its services business to CSC (2017)

Also a Reverse Morris Trust, but the listed company that survives is the spun-off child.

* Hewlett Packard Enterprise (HPE) moved its services business into a new subsidiary, Everett.
* Everett borrowed money to pay 3.0 billion USD to HPE, the cash part of the price.
* HPE shareholders received 0.085904 Everett shares per HPE share held (a pure spin-off).
* Legally Everett bought CSC, economically CSC is the buyer. Each CSC share was converted into 1
  Everett share.
* The real cost is 13.5 billion USD: 9.5 billion in shares, the 3.0 billion in cash, and 1.0 billion
  of debt and pension liabilities taken over from HPE.
* Everett was renamed DXC. Everett and DXC are the same row in the `Company` table.

```
# HPE
events {
  counterparty_id: <DXC>
  spinoff { side: PARENT }
}
events {
  counterparty_id: <CSC>
  acquisition { side: SELLER }
}
# DXC
events {
  counterparty_id: <HPE>
  spinoff { side: CHILD type: PURE exch_ratio: 0.085904 }
}
events {
  counterparty_id: <CSC>
  acquisition { side: TARGET }
}
events {
  counterparty_id: <CSC>
  security_exchange { from_security_id: <CSC> to_security_id: <DXC> ratio: 1 }
}
# CSC
events {
  counterparty_id: <DXC>
  acquisition {
    side: BUYER
    stake: 1
    transaction_cost: 13.5e9
    cash_amount: 3.0e9
    compensation: MIXED_CASH_STOCK
  }
}
```

`Company.details`:

* DXC: a private subsidiary of HPE named Everett, then a public company named DXC.
* CSC: a public company, then a private subsidiary of DXC.
