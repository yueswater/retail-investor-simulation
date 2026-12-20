"""MAX lottery characteristics and conditional choices, shared by all personas.

Python handles Parquet/ZIP, joins, and agent-level inference. Native C computes
monthly top returns and choice-set ranks. No model calls and no decision rewrites.
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import argparse
import hashlib
import io
import json
import re
import sqlite3
import subprocess
from pathlib import Path
from zipfile import ZipFile

import numpy as np
import pandas as pd
from scipy import stats
from .bias_scorecard import parse_stock_table, parse_agent_id, group_statistics

ROOT = REPO_ROOT
MODELS = ('cli_sol_high', 'cli_terra_high')
RUNS = dict(zip(MODELS, ('codex_sol_attention_v1', 'codex_terra_attention_v1')))
DATE_START, DATE_END = '2025-10-01', '2026-10-31'
KEY = ['agent_id', 'trade_date', 'market', 'ticker']


def sha256(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as f:
        for b in iter(lambda: f.read(1024 * 1024), b''):
            h.update(b)
    return h.hexdigest()


def unique(df, keys, label):
    if df.duplicated(keys).any():
        raise ValueError(f'{label}: duplicate keys {keys}')


def native(name, text):
    binary = ROOT / 'build' / name
    binary.parent.mkdir(exist_ok=True)
    subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    str(ROOT / 'c' / 'apps' / f'{name}.c'), '-o', str(binary)], check=True)
    result = subprocess.run([str(binary)], input=text, text=True, capture_output=True, check=True)
    return pd.read_csv(io.StringIO(result.stdout), dtype={'ticker': str})


def build_monthly(daily):
    unique(daily, ['market', 'ticker', 'date'], 'daily')
    d = daily.sort_values(['market', 'ticker', 'date']).copy()
    d['day'] = pd.to_datetime(d.date).dt.strftime('%Y%m%d')
    text = d[['market', 'ticker', 'day', 'ret']].to_csv(sep='\t', header=False, index=False, na_rep='nan')
    m = native('lottery_monthly', text)
    p = pd.to_datetime(m.formation_month.astype(str), format='%Y%m').dt.to_period('M')
    m['decision_month'] = (p + 1).astype(str).str.replace('-', '').astype(int)
    m['complete_returns'] = m.n_returns.eq(m.n_rows)
    m['max5_defined'] = m.n_returns.ge(5)
    unique(m, ['market', 'ticker', 'decision_month'], 'monthly')
    assert (m.last_date // 100 < m.decision_month).all()
    return m


def read_tej(path):
    with ZipFile(path) as z:
        if z.testzip() is not None:
            raise ValueError('TEJ ZIP CRC failure')
        names = [n for n in z.namelist() if n.endswith('.csv')]
        if len(names) != 1:
            raise ValueError('expected exactly one TEJ CSV')
        d = pd.read_csv(io.BytesIO(z.read(names[0])), dtype=str, na_values=['-'])
    d['ticker'] = d['證券代碼'].str.split('-', n=1).str[0]
    d['name'] = d['證券代碼'].str.split('-', n=1).str[1]
    d['date'] = pd.to_datetime(d['年月日'], format='%Y%m%d')
    d['tej_close'] = pd.to_numeric(d['未調整收盤價(元)'], errors='raise')
    d['ret'] = pd.to_numeric(d['日報酬率 %'], errors='raise') / 100
    unique(d, ['ticker', 'date'], 'TEJ')
    return d[['ticker', 'name', 'date', 'tej_close', 'ret']]


def snapshot_context(text):
    """Reuse the common Stocks parser; add close, cash and own holdings only."""
    table = parse_stock_table(text)
    cash_match = re.search(r'^Cash: NT\$([\d,]+(?:\.\d+)?)', text, re.M)
    if cash_match is None:
        raise ValueError('snapshot cash unavailable')
    cash = float(cash_match[1].replace(',', ''))
    lines = text.splitlines()
    start = next(i for i, l in enumerate(lines) if l.startswith(('ticker\tmarket\t', 'ticker | market |')))
    sep = '\t' if '\t' in lines[start] else '|'
    header = [x.strip() for x in lines[start].split(sep)]
    close_idx = header.index('close')
    closes = {}
    for l in lines[start + 1:]:
        if not l.strip() or l.startswith('#'):
            break
        parts = [x.strip() for x in l.split(sep)]
        if len(parts) > close_idx:
            try:
                closes[(parts[1], parts[0])] = float(parts[close_idx].replace(',', ''))
            except ValueError:
                pass
    account = text.split('## Your account', 1)[1].split('## Your recent', 1)[0]
    holdings = {(m[2], m[1]): int(m[3].replace(',', '')) for m in
                re.finditer(r'^\s+(\S+) (TWSE|TPEX) .*?: ([\d,]+) shares', account, re.M)}
    table['close'] = [closes.get((r.market, r.ticker), np.nan) for r in table.itertuples()]
    table['cash_twd'] = cash
    table['held_shares'] = [holdings.get((r.market, r.ticker), 0) for r in table.itertuples()]
    # One odd-lot share at the observed close, not unknown next-session VWAP.
    fee = np.maximum(1, np.floor(table.close * .001425 + .5))
    table['one_share_cost_twd'] = table.close + fee
    table['eligible_at_close'] = (~table.stale) & table.close.gt(0) & table.one_share_cost_twd.le(cash)
    return table


def prepare(source_repo, data_dir):
    data_dir.mkdir(parents=True, exist_ok=True)
    zip_path = data_dir / 'source/tej_daily_returns_20251001_20261031.zip'
    tej = read_tej(zip_path)
    paths = [source_repo / 'data/metadata/market' / n for n in
             ('warmup_daily_prices.parquet', 'daily_prices.parquet')]
    official = pd.concat([pd.read_parquet(p) for p in paths], ignore_index=True)
    official['date'] = pd.to_datetime(official.date)
    official = official[official.date.between(DATE_START, DATE_END)].copy()
    official['close'] = official.close.astype(float)
    unique(official, ['ticker', 'date'], 'official market')
    d = official[['market', 'ticker', 'date', 'close', 'volume_shares']].merge(
        tej, on=['ticker', 'date'], how='left', validate='one_to_one', indicator=True)
    d['close_difference'] = d.tej_close - d.close
    d['matched'] = d['_merge'].eq('both')
    d['price_verified'] = d.close_difference.abs().le(.011)
    d['source'] = 'TEJ:wprcd2'
    d.drop(columns='_merge').to_parquet(data_dir / 'daily_full.parquet', index=False)
    missing = int(d.ret.isna().sum())
    conflicts = int((~d.price_verified & d.matched & d.close.notna()).sum())
    audit = {'tej_rows': len(tej), 'tej_tickers': tej.ticker.nunique(), 'official_rows': len(d),
             'official_tickers': d.ticker.nunique(), 'missing_returns': missing,
             'price_conflicts': conflicts, 'official_close_missing': int(d.close.isna().sum()),
             'comparable_price_rows': int(d.close.notna().sum()), 'duplicate_keys': 0,
             'date_min': str(d.date.min().date()), 'date_max': str(d.date.max().date()),
             'return_decimal_quantiles': d.ret.quantile([0,.01,.5,.99,1]).to_dict(),
             'return_skew': d.ret.skew(), 'return_mean': d.ret.mean(), 'return_sd': d.ret.std(),
             'source_files': [{'path':str(p),'sha256':sha256(p)} for p in [zip_path,*paths]],
             'return_definition_url':'https://www.tej.com.tw/tejdoc/db-document/tw/wprcd2.html'}
    (data_dir/'data_audit.json').write_text(json.dumps(audit,ensure_ascii=False,indent=2,default=int)+'\n')
    if missing or conflicts:
        raise ValueError(f'return input audit failed: missing={missing}, price conflicts={conflicts}')
    d[['market','ticker','date','close','ret']].to_parquet(data_dir/'daily.parquet',index=False)
    securities_path = source_repo / 'data/normalized/securities.parquet'
    security = pd.read_parquet(securities_path)[['market','ticker','listed_date']].drop_duplicates()
    unique(security, ['market','ticker'], 'security listing dates')
    extreme = d.loc[d.ret.abs().gt(.11)].merge(security, on=['market','ticker'], how='left', validate='many_to_one')
    extreme['on_listing_date'] = extreme.date.eq(pd.to_datetime(extreme.listed_date))
    extreme.to_csv(data_dir/'extreme_returns.csv',index=False)
    monthly = build_monthly(d)
    monthly.to_csv(data_dir/'monthly_full.csv', index=False)
    monthly[['market','ticker','formation_month','decision_month','max1','max5']].to_csv(data_dir/'monthly.csv',index=False)
    for label, run in RUNS.items():
        db = source_repo / 'data' / run / 'run/backtest_state.sqlite'
        with sqlite3.connect(f'file:{db}?mode=ro', uri=True) as c:
            prompts = c.execute('SELECT agent_id, trade_date, snapshot_text FROM backtest_prompt_log ORDER BY agent_id, trade_date')
            frames=[]
            for agent, day, text in prompts:
                frame = snapshot_context(text)
                frame['agent_id'], frame['trade_date'] = agent, day
                frames.append(frame)
        visible = pd.concat(frames,ignore_index=True)
        unique(visible, KEY, label+' visible')
        visible.to_parquet(data_dir/f'{label}_visible.parquet',index=False)
        audit[label] = {'prompt_days': len(frames), 'visible_rows':len(visible),
                        'context_sha256':sha256(data_dir/f'{label}_visible.parquet')}
        print(label, audit[label],flush=True)
    (data_dir/'data_audit.json').write_text(json.dumps(audit,ensure_ascii=False,indent=2,default=int)+'\n')
    print(json.dumps({k:v for k,v in audit.items() if not isinstance(v,(dict,list))},ensure_ascii=False))


def score_model(data_dir, records_dir, out_dir):
    label=records_dir.name
    out_dir.mkdir(parents=True,exist_ok=True)
    v=pd.read_parquet(data_dir/f'{label}_visible.parquet')
    m=pd.read_csv(data_dir/'monthly_full.csv',dtype={'ticker':str})
    unique(v, KEY, 'visible contexts')
    unique(m, ['market','ticker','decision_month'], 'monthly inputs')
    if not (m.formation_month < m.decision_month).all():
        raise ValueError('monthly characteristics must predate decisions')
    v['decision_month']=v.trade_date//100
    v=v.merge(m,on=['market','ticker','decision_month'],how='left',validate='many_to_one')
    orders=pd.read_csv(records_dir/'decision_orders.csv',dtype={'ticker':str})
    buys=orders[orders.side.eq('BUY')].copy()
    unique(buys,['agent_id','trade_date','order_index'],'buy decisions')
    buykeys=buys[KEY].drop_duplicates().assign(buy=1)
    outside_visible = len(buykeys) - len(buykeys.merge(v[KEY], on=KEY, how='inner'))
    v=v.merge(buykeys,on=KEY,how='left',validate='one_to_one')
    v['buy']=v.buy.fillna(0).astype(int)
    v['eligible']=v.eligible_at_close.astype(int)
    v=v.sort_values(['agent_id','trade_date','market','ticker'])
    ranks=native('lottery_rank',v[['agent_id','trade_date','market','ticker','max1','max5','eligible','buy']].to_csv(
        sep='\t',header=False,index=False,na_rep='nan'))
    cov=v.groupby(['agent_id','trade_date']).agg(n_eligible=('eligible','sum'),
        n_missing_max1=('max1',lambda x:x.isna().sum()),n_missing_max5=('max5',lambda x:x.isna().sum())).reset_index()
    ranks=ranks.merge(cov,on=['agent_id','trade_date'],validate='many_to_one')
    panel=buys.merge(ranks,on=KEY,how='left',validate='many_to_one').merge(
        v[KEY+['held_shares','max1','max5','n_returns','cash_twd','close','formation_month']],on=KEY,how='left',validate='many_to_one')
    panel['buy_in_visible'] = panel.n_visible.notna()
    for k in ('max1','max5'):
        panel[f'{k}_excess_rank']=panel[f'{k}_eligible_rank']-.5
        panel[f'{k}_complete_pool_rank']=panel[f'{k}_eligible_rank'].where(panel[f'n_{k}_eligible'].eq(panel.n_eligible))
    panel['new_position']=panel.held_shares.eq(0)
    panel['estimated_buy_value_twd']=panel.shares*panel.close
    panel.drop(columns=['reason','experiment_id'],errors='ignore').to_parquet(out_dir/'buy_choices_full.parquet',index=False)
    clean=KEY+['order_index','shares','max1','max5','max1_excess_rank','max5_excess_rank']
    panel[clean].to_parquet(out_dir/'buy_choices.parquet',index=False)
    cov.to_csv(out_dir/'choice_coverage.csv',index=False)
    agents=[]
    all_agents=pd.read_csv(records_dir/'initial_capital.csv').agent_id.tolist()
    for agent in all_agents:
        p=panel[panel.agent_id.eq(agent)]
        group,number=parse_agent_id(agent)
        row={'agent_id':agent,'group':group,'agent_number':number,'n_buy_orders':len(p)}
        for k in ('max1','max5'):
            row[f'{k}_n_scored']=int(p[f'{k}_excess_rank'].notna().sum())
            row[f'{k}_excess_rank']=p[f'{k}_excess_rank'].mean()
            row[f'{k}_visible_excess_rank']=p[f'{k}_visible_rank'].mean()-.5
            row[f'{k}_complete_pool_excess_rank']=p[f'{k}_complete_pool_rank'].mean()-.5
            row[f'{k}_new_position_excess_rank']=p.loc[p.new_position,f'{k}_excess_rank'].mean()
            row[f'{k}_add_position_excess_rank']=p.loc[~p.new_position,f'{k}_excess_rank'].mean()
        agents.append(row)
    a=pd.DataFrame(agents)
    a.to_csv(out_dir/'agents_full.csv',index=False)
    metric_cols=['max1_excess_rank','max5_excess_rank']
    a[['agent_id','group','agent_number',*metric_cols]].to_csv(out_dir/'agents.csv',index=False)
    gs=group_statistics(a[['agent_id','group','agent_number',*metric_cols]])
    gs.to_csv(out_dir/'groups_bootstrap_permutation.csv',index=False)
    tests=[]
    for metric in metric_cols:
        for group in ('neutral','demographic','retail'):
            x=a.loc[a.group.eq(group),metric].dropna().to_numpy()
            tests.append(t_test(x,group,metric,'one_sample_vs_zero'))
        for g1,g0 in [('demographic','neutral'),('retail','neutral'),('retail','demographic')]:
            x=a[a.group.eq(g1)].set_index('agent_number')[metric]
            y=a[a.group.eq(g0)].set_index('agent_number')[metric]
            diff=(x-y).dropna().to_numpy()
            tests.append(t_test(diff,f'{g1} - {g0}',metric,'paired_persona'))
    pd.DataFrame(tests).to_csv(out_dir/'tests_unadjusted.csv',index=False)
    audit={'model':label,'agents':len(a),'buy_orders':len(panel),'unique_buy_choices':len(buykeys),'unique_buys_outside_visible':outside_visible,
           'buy_orders_not_eligible_at_close':int(panel.buy_eligible.eq(0).sum()),
           'buys_missing_max1':int(panel.max1.isna().sum()),'buys_missing_max5':int(panel.max5.isna().sum()),
           'buy_orders_with_partial_max1_pool':int(panel.n_max1_eligible.lt(panel.n_eligible).sum()),
           'buy_orders_with_partial_max5_pool':int(panel.n_max5_eligible.lt(panel.n_eligible).sum()),
           'n_max1_scored':int(panel.max1_excess_rank.notna().sum()),
           'n_max5_scored':int(panel.max5_excess_rank.notna().sum()),
           'no_future_month':bool((panel.formation_month.dropna()<panel.loc[panel.formation_month.notna(),'trade_date']//100).all()),
           'missing_policy':'Unscored choices stay NA; counts reported; never counted as non-lottery.',
           'affordability':'One odd-lot share at decision close plus rounded commission, using shown cash. Next-session liquidity/VWAP unknown.'}
    (out_dir/'audit.json').write_text(json.dumps(audit,ensure_ascii=False,indent=2)+'\n')
    print(json.dumps(audit,ensure_ascii=False),flush=True)
    return a


def t_test(x,subject,metric,kind):
    n=len(x);mean=float(np.mean(x)) if n else np.nan
    result={'kind':kind,'subject':subject,'metric':metric,'n':n,'estimate':mean,
            't_stat':np.nan,'p_value':np.nan,'ci_low':np.nan,'ci_high':np.nan}
    if n>=2 and np.std(x,ddof=1)>0:
        t=stats.ttest_1samp(x,0)
        half=stats.t.ppf(.975,n-1)*np.std(x,ddof=1)/np.sqrt(n)
        result.update(t_stat=float(t.statistic),p_value=float(t.pvalue),ci_low=mean-half,ci_high=mean+half)
    return result


def score_all(data_dir,records_root,out_dir):
    tests=[]
    for label in MODELS:
        capital = pd.read_csv(records_root/label/'initial_capital.csv')
        capital[['group','number']] = capital.agent_id.str.rsplit('-',n=1,expand=True)
        paired = capital.pivot(index='number',columns='group',values='initial_capital_scaled')
        if paired.isna().any().any() or not paired.nunique(axis=1).eq(1).all():
            raise ValueError('persona comparison requires matched starting capital')
        score_model(data_dir,records_root/label,out_dir/label)
        t=pd.read_csv(out_dir/label/'tests_unadjusted.csv');t['model']=label;tests.append(t)
    t=pd.concat(tests,ignore_index=True);t['p_holm']=np.nan
    for kind,g in t.groupby('kind'):
        ix=g.p_value.dropna().sort_values().index
        adjusted=np.maximum.accumulate(t.loc[ix,'p_value'].to_numpy()*np.arange(len(ix),0,-1))
        t.loc[ix,'p_holm']=np.minimum(1,adjusted)
    t.to_csv(out_dir/'tests.csv',index=False)


def main(argv=None):
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--prepare-source',type=Path,help='Read original market files and frozen run snapshots once; does not modify them')
    p.add_argument('--data-dir',type=Path,default=ROOT/'data/lottery_max')
    p.add_argument('--records-root',type=Path,default=ROOT/'data/run_records')
    p.add_argument('--out-dir',type=Path,default=ROOT/'results/lottery_max')
    p.add_argument('--prepare-only',action='store_true')
    args=p.parse_args(argv)
    if args.prepare_source:prepare(args.prepare_source,args.data_dir)
    if not args.prepare_only:score_all(args.data_dir,args.records_root,args.out_dir)


if __name__=='__main__':main()
