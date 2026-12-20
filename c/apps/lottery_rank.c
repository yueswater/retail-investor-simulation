/* Conditional midranks in the actual visible choice set. No future prices.
 * Sorted TSV input: agent day market ticker MAX MAX5 eligible buy.
 * NaN scores stay missing; ties receive midranks; singleton sets stay missing.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define CAP 10000
typedef struct {char market[16],ticker[24];double score[2];int eligible,buy;} Row;
static Row rows[CAP];
static void flush(const char *agent,int day,int n) {
    for(int i=0;i<n;i++) if(rows[i].buy) {
        printf("%s,%d,%s,%s,%d,%d",agent,day,rows[i].market,rows[i].ticker,n,rows[i].eligible);
        for(int k=0;k<2;k++)for(int mode=0;mode<2;mode++) {
            int count=0,below=0,ties=0;
            for(int j=0;j<n;j++)if(isfinite(rows[j].score[k])&&(!mode||rows[j].eligible)){
                count++;below+=rows[j].score[k]<rows[i].score[k];ties+=rows[j].score[k]==rows[i].score[k];
            }
            printf(",%d,",count);
            if(isfinite(rows[i].score[k])&&count>1&&(!mode||rows[i].eligible))printf("%.17g",(below+0.5*(ties-1))/(count-1));
        }
        putchar('\n');
    }
}
int main(void){
    char line[512],agent[64],prev[64]="",extra;int day,prevday=0,n=0;Row r;
    puts("agent_id,trade_date,market,ticker,n_visible,buy_eligible,n_max1_visible,max1_visible_rank,n_max1_eligible,max1_eligible_rank,n_max5_visible,max5_visible_rank,n_max5_eligible,max5_eligible_rank");
    while(fgets(line,sizeof line,stdin)){
        if(sscanf(line,"%63s %d %15s %23s %lf %lf %d %d %c",agent,&day,r.market,r.ticker,&r.score[0],&r.score[1],&r.eligible,&r.buy,&extra)!=8 ||
           (r.eligible!=0&&r.eligible!=1)||(r.buy!=0&&r.buy!=1)||isinf(r.score[0])||isinf(r.score[1]))return 2;
        int cmp=strcmp(agent,prev);if(cmp<0||(cmp==0&&day<prevday))return 2;
        if(cmp||day!=prevday){if(n)flush(prev,prevday,n);n=0;}
        if(n==CAP)return 2;
        for(int j=0;j<n;j++)if(!strcmp(rows[j].market,r.market)&&!strcmp(rows[j].ticker,r.ticker))return 2;
        rows[n++]=r;strcpy(prev,agent);prevday=day;
    }
    if(ferror(stdin))return 2;
    if(n)flush(prev,prevday,n);
    return ferror(stdout)?2:0;
}
