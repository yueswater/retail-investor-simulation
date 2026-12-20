// Batched integer replay for threshold search. Values are in 1/10000 TWD.
// Same settlement order and rounding as ewma_cash.replay; verified separately.
#include <algorithm>
#include <cstdint>
using I = int64_t;
constexpr I unit = 10000;
static inline I fee(I q, I p) {
    return q ? std::max<I>(q>=1000 ? 20 : 1,(q*p*1425+5000000000LL)/10000000000LL)*unit : 0;
}
static inline I sale(I q,I p) {
    return q*p-fee(q,p)-(q*p+500*unit)/(1000*unit)*unit;
}
extern "C" void simulate(int n,int m,int k,const I* cash,const I* nav,const I* price,
    const I* close,const I* ent,const I* pay,const double* rule,const double* params,double* out,
    double *path) {
    for(int r=0;r<k;r++) {
        double theta=params[2*r],alpha=params[2*r+1];
        double gain=0,fees=0,need=0,peak=0,miss=0,win=0,loss=0,dd=0,ret=0,exitgain=0,spent=0;
        for(int j=0;j<m;j++) {
            I q=0,delta=0,owed=0,shortfall=0,gap=0,total=0;
            double high=nav[j],draw=0;
            for(int i=1;i<n;i++){
                int ix=i*m+j,prev=ix-m;
                I p=price[i];
                if(pay[i]){delta+=owed; owed=0;}
                owed+=q*ent[i];
                I available=cash[ix]+delta;
                if(available<0){
                    shortfall=std::max(shortfall,-available);
                    I l=0,h=q;
                    while(l<h){
                        I mid=(l+h)/2;
                        if(sale(mid,p)>=-available)h=mid;else l=mid+1;
                    }
                    delta+=sale(h,p); total+=fee(h,p); q-=h;
                    gap=std::max(gap,-cash[ix]-delta);
                } else if(!gap) {
                    double floor=rule ? rule[prev] : theta;
                    I target=I(alpha*std::max(0.,cash[prev]-floor*nav[prev]));
                    I budget=std::min(available,target-q*close[i-1]);
                    if(budget>=p){
                        I buy=budget/p;
                        while(buy*p+fee(buy,p)>budget) --buy;
                        I charge=fee(buy,p);
                        total+=charge; delta-=buy*p+charge; spent+=buy*p+charge; q+=buy;
                    }
                }
                I value=nav[ix]+delta+owed+q*close[i];
                high=std::max(high,double(value));
                draw=std::min(draw,value/high-1);
                if(path){
                    double *v=path+((r*n+i)*3);
                    v[0]+=delta+owed+sale(q,close[i]);v[1]+=shortfall>0;v[2]+=gap>0;
                }
            }
            I diff=delta+owed+q*close[n-1];
            gain+=diff; fees+=total; need+=shortfall>0; peak+=shortfall;miss+=gap>0;
            win+=diff>0;loss+=diff<0; dd+=draw;
            ret+=double(nav[(n-1)*m+j]+diff)/nav[j]-1;
            exitgain+=delta+owed+sale(q,close[n-1]);
        }
        double vals[]={gain/unit,exitgain/unit,fees/unit,need,peak/unit,miss,win,loss,dd*100/m,ret*100/m,spent/unit};
        std::copy(vals,vals+11,out+r*11);
    }
}
