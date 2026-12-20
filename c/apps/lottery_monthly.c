/* MAX and MAX(5), Bali, Cakici & Whitelaw (2011).
 * Input sorted by market,ticker,date: market<TAB>ticker<TAB>YYYYMMDD<TAB>return_decimal.
 * Missing returns are literal nan. Never clips, fills, or drops negative maxima.
 * Monthly outputs are assigned to the NEXT calendar month by the Python adapter.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

typedef struct { char market[16], ticker[24]; int month, rows, n, first, last; double top[5]; } Month;
static void emit(Month *m) {
    if (!m->rows) return;
    printf("%s,%s,%d,%d,%d,%d,%d,",m->market,m->ticker,m->month,m->rows,m->n,m->first,m->last);
    if(m->n) printf("%.17g",m->top[0]);
    putchar(',');
    if(m->n>=5) {double sum=0; for(int j=0;j<5;j++) sum+=m->top[j]; printf("%.17g",sum/5.0);}
    putchar('\n');
}
int main(void) {
    char line[256],market[16],ticker[24],key[48],prevkey[48]="",extra;
    int date=0,prevdate=0; double r; Month m={0};
    puts("market,ticker,formation_month,n_rows,n_returns,first_date,last_date,max1,max5");
    while(fgets(line,sizeof line,stdin)) {
        if(!strchr(line,'\n') && !feof(stdin)) {fputs("overlong input\n",stderr); return 2;}
        if(sscanf(line,"%15s %23s %d %lf %c",market,ticker,&date,&r,&extra)!=4 || date<19000101 || date>29991231 ||
           date%100<1 || date%100>31 || date/100%100<1 || date/100%100>12 || isinf(r) || (isfinite(r)&&r < -1.0)) {
            fputs("invalid input row\n",stderr); return 2;
        }
        snprintf(key,sizeof key,"%s/%s",market,ticker);
        int cmp=strcmp(key,prevkey);
        if(cmp<0 || (cmp==0 && date<=prevdate)) {fputs("unsorted or duplicate input\n",stderr);return 2;}
        if(strcmp(m.market,market)||strcmp(m.ticker,ticker)||m.month!=date/100) {
            emit(&m); memset(&m,0,sizeof m); strcpy(m.market,market);strcpy(m.ticker,ticker);m.month=date/100;m.first=date;
            for(int j=0;j<5;j++)m.top[j]=-INFINITY;
        }
        m.rows++;m.last=date;
        if(isfinite(r)) {m.n++;for(int j=0;j<5;j++)if(r>m.top[j]){for(int k=4;k>j;k--)m.top[k]=m.top[k-1];m.top[j]=r;break;}}
        strcpy(prevkey,key);prevdate=date;
    }
    if(ferror(stdin)) return 2;
    emit(&m); return ferror(stdout)?2:0;
}
