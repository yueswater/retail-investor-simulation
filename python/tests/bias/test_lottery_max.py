import subprocess
import numpy as np
import pandas as pd
import pytest
from sinopac.bias.lottery_max import build_monthly, native, snapshot_context


def test_monthly_negative_ties_missing_and_next_month():
    d=pd.DataFrame({'market':['TWSE']*8,'ticker':['1234']*8,
        'date':pd.to_datetime(['2025-12-01','2025-12-02','2025-12-03','2025-12-04',
                               '2025-12-05','2025-12-08','2025-12-09','2026-01-02']),
        'ret':[-.1,-.2,-.3,-.4,-.5,-.6,np.nan,9.]})
    m=build_monthly(d)
    assert m.iloc[0].max1==pytest.approx(-.1)
    assert m.iloc[0].max5==pytest.approx(-.3)
    assert m.iloc[0].n_returns==6 and m.iloc[0].n_rows==7
    assert m.iloc[0].decision_month==202601
    assert m.iloc[1].decision_month==202602
    assert m.iloc[1].max1==9 and np.isnan(m.iloc[1].max5)


def test_duplicate_monthly_keys_fail():
    d=pd.DataFrame({'market':['TWSE']*2,'ticker':['1234']*2,
                    'date':pd.to_datetime(['2025-12-01']*2),'ret':[.1,.2]})
    with pytest.raises(ValueError,match='duplicate'):build_monthly(d)


def test_conditional_ranks_ties_affordability_and_missing():
    text=('neutral-01 20260102 TWSE 1111 .1 .05 1 1\n'
          'neutral-01 20260102 TWSE 2222 .1 nan 1 0\n'
          'neutral-01 20260102 TWSE 3333 .2 .15 0 1\n')
    r=native('lottery_rank',text)
    a=r.iloc[0];b=r.iloc[1]
    assert a.max1_visible_rank==.25
    assert a.max1_eligible_rank==.5
    assert a.n_max5_eligible==1 and np.isnan(a.max5_eligible_rank)
    assert b.max1_visible_rank==1 and np.isnan(b.max1_eligible_rank)


def test_c_rejects_duplicate_and_unsorted_input():
    for text in ['TWSE 1111 20251201 .1\nTWSE 1111 20251201 .2\n',
                 'TWSE 1111 20251202 .1\nTWSE 1111 20251201 .2\n']:
        with pytest.raises(subprocess.CalledProcessError):native('lottery_monthly',text)


def test_context_cash_holding_and_stale():
    text='''## Stocks

ticker\tmarket\tname\tclose\t1d\tvolume/20d avg
1111\tTWSE\tA\t100\t+1%\t2x
2222\tTWSE\tB\t200\t+1%\t2x\tdid not trade today

## Your account

Cash: NT$150
Holdings:
  1111 TWSE A: 1,000 shares | average cost 80

## Your recent decisions
'''
    t=snapshot_context(text)
    assert t.held_shares.tolist()==[1000,0]
    assert t.eligible_at_close.tolist()==[True,False]
    assert t.one_share_cost_twd.tolist()==[101,201]


def test_outside_visible_buy_stays_missing(tmp_path, monkeypatch):
    from sinopac.bias import lottery_max as lm
    data = tmp_path / 'data'; records = tmp_path / 'cli_sol_high'
    data.mkdir(); records.mkdir()
    pd.DataFrame({
        'agent_id':['neutral-01']*2, 'trade_date':[20260102]*2,
        'market':['TWSE']*2, 'ticker':['1111','2222'],
        'eligible_at_close':[True]*2, 'held_shares':[0]*2,
        'cash_twd':[1000]*2, 'close':[10,20],
    }).to_parquet(data/'cli_sol_high_visible.parquet')
    pd.DataFrame({
        'market':['TWSE']*2, 'ticker':['1111','2222'],
        'formation_month':[202512]*2, 'decision_month':[202601]*2,
        'max1':[.1,.2], 'max5':[.05,.15], 'n_returns':[20]*2,
    }).to_csv(data/'monthly_full.csv',index=False)
    pd.DataFrame({
        'agent_id':['neutral-01']*2, 'trade_date':[20260102]*2,
        'market':['TWSE']*2, 'ticker':['1111','9999'],
        'side':['BUY']*2, 'order_index':[0,1], 'shares':[1]*2,
    }).to_csv(records/'decision_orders.csv',index=False)
    pd.DataFrame({'agent_id':['neutral-01']}).to_csv(records/'initial_capital.csv',index=False)
    monkeypatch.setattr(lm, 'group_statistics', lambda _: pd.DataFrame({'unused':[]}))
    out = tmp_path/'out'
    a = lm.score_model(data, records, out)
    p = pd.read_parquet(out/'buy_choices_full.parquet')
    assert len(p)==2 and not p.iloc[1].buy_in_visible
    assert np.isnan(p.iloc[1].max1_excess_rank)
    assert p.iloc[0].max1_excess_rank == -.5
    assert a.iloc[0].n_buy_orders==2 and a.iloc[0].max1_n_scored==1
