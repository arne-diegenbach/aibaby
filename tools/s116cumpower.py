#!/usr/bin/env python3
# §116 step 4 pre-flight (ROADMAP "§116 STEP 4 REGISTERED"): P(the total line passes | the row
# step costs nothing), noise model = n115 - pre-ship as §115 step 3 read it (results/s115-bat.log),
# at step 4 n, at the measured SD and at 1.5 x SD. Run: python3 -I tools/s116cumpower.py
from math import sqrt, erf
Phi = lambda z: 0.5*(1+erf(z/sqrt(2)))
# row: (n_step, mu = n115 - preship, SE_old, n_old, margin m, learning?)
rows = [("g2",384,-0.0064,0.0071,763,0.0752,True),
        ("teachsound",192,-1.3036,0.5126,192,4.0466,True),
        ("vocallearn",192,-5.0677,1.4704,96,8.2303,True),
        ("retain",384,-0.0144,0.0059,192,0.0471,True),
        ("turntake",12,0.0019,0.0035,12,0.0845,False),
        ("imitate",12,-0.0080,0.0108,24,0.0931,False),
        ("quietecho",48,0.0079,0.0090,24,0.0748,False)]
for hd in (1.0,1.5):
    prod=1
    print("headroom",hd)
    for name,n,mu,se0,n0,m,learn in rows:
        sd = se0*sqrt(n0)*hd; se = sd/sqrt(n)
        thr_ni = -m+2*se
        if learn:  # s113_row_read: passes (NON-INFERIOR or COST WITHIN MARGIN) iff Lo > -m
            p = 1-Phi((thr_ni-mu)/se)
        else:      # s110_row_read guard row: passes iff Lo > -m and not HARMS (Hi >= 0)
            thr = max(thr_ni, -2*se)
            p = 1-Phi((thr-mu)/se)
        prod*=p
        print(f"  {name:11s} n {n:4d} SD {sd:.4f} SE {se:.4f}  P(pass) {p:.3f}")
    print("  product (rows taken as independent; g4, snapshot certain if no failure):", round(prod,3))
# vocallearn at other n, headroom 1.0 and 1.5
for n in (96,192,384,768):
    for hd in (1.0,1.5):
        sd=1.4704*sqrt(96)*hd; se=sd/sqrt(n); p=1-Phi((-8.2303+2*se+5.0677)/se)
        print("vocal n",n,"hd",hd,"P",round(p,3))
