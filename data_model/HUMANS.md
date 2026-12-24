# Accounting notes for humans

Reminders of the accounting concepts behind the fields of the model. They do not describe how the
model encodes data, AI agents should ignore this document.

## Income statement

* **Gross profit**: revenue minus the cost of sales. Some companies do not report it because they
  group their costs by what was bought (materials, salaries, depreciation...) instead of what it was
  spent for (cost of sales, R&D, marketing...). Without a cost of sales line, there is no gross
  profit.

## Balance sheet

* **Remaining Performance Obligations (RPO)**: contracted revenue not yet recognized. Disclosed in
  the notes (ASC 606, IFRS 15), it is mostly off balance sheet.

## Cash flow statement

* **Operating cash flow (OCF)**: the cash a company brings in from its day-to-day business
  operations. Definitions vary by accounting standard but are roughly similar.

  ```
  ocf = net income
      + non-cash expenses
      - delta non-cash working capital
  ```

  * Non-cash expenses: depreciation, amortization...
  * Non-cash working capital: accounts receivable, inventory, -accounts payable...
  * Under GAAP since we use net income, some financing cash flows (like interest) ARE in the OCF.
* **Free cash flow (FCF)**: the cash cushion available for discretionary moves like paying
  dividends, buying back shares, paying down debt...

  ```
  fcf = ocf - capital expenditures
  ```

* **Cash flow from investing**: the cash transactions from investment activities, not included in
  the OCF. This includes CapEx, buying/selling marketable securities, acquiring/divesting M&A...
* **Cash flow from financing**: the cash transactions a company engages in to fund its operations by
  acquiring financial resources or modifying capital structure, excluding operating and investment
  cash flows. This includes cash flows from long term debt, dividend distributions, stock
  offerings...
* **Stock-based compensation**: the cost of paying employees in shares or stock options. It is not
  paid in cash, so it is added back in the OCF and never reduces the FCF. The expense is fixed when
  the shares are granted: if the stock soars, the dilution costs shareholders more than reported.

## Capital goods

* **Backlog**: value of the orders received but not yet fulfilled.
* **Order intake**: value of the new orders received during the period.

## Banks

* **Net interest income**: interest earned on loans and securities minus interest paid on deposits
  and debt.
* **Non-interest revenue**: fees, commissions, trading and all other revenue that is not interest.
* **Credit loss provisions**: expense booked for expected credit losses (CECL under US GAAP, IFRS 9
  under IFRS).

## Insurance

* **Combined ratio**: the share of the premiums consumed by claims and expenses.

  ```
  combined ratio = (claims + expenses) / earned premiums
  ```

* **Total investments**: size of the portfolio where the float is invested.
* **Net investment income**: interests, dividends and rents earned on the total investments.
