"""Where the Korean / Asian program holds an address of data that lies 8 or 16 bytes higher on the US disc (regions.py).

Only places (addresses, each as the distance from the one before, packed): nothing of the game. Made by the development
repository's scripts/asia_map.py comparison, 2026-12-28.
"""
import base64
import zlib

# (what is added, in an instruction or a pointer in the data, the places)
PACKED = (
    (8, True, (
        'c-nP&2b5)1mG;_upM3Luv0lBZdX-+~uGH1lsk*BZsRIo(&@@3LG<1U`13{E-zy=xwB-7v!CA285q#?)*GX$3`K^R6573CMye{f{@4LA;t|GuxP'
        'ov@bYy%X-a>D+Vn{`U9Xd-a7eJ^@d)qe1}@N-q6I`x0tYS0filHvu{nB(n@Cwot;|+dbfY;seSmdQCRA7GcD@Mp`e0Niy8p#l2a7{Lj#+@5e^<'
        'Yp9jDIss_|S4%}#cG<(*p91v^ybe+TZ28<<g1A2VXZqhwceQcW4Kt&;%oKhj8m)VA_M#%-?Ki!zHO3-d!1;?7yW-18K$Uxe4#GF!M?mVdJ|J<4'
        'epUSeej?t{`v&5<nbAEzGq`_2^7xz|sKygrBOsfPd!aEC-y|t{-y<M25u8ulMf9Dfhs7U7^B$SptO4!bDVm+8yHS*1nHk}Y7WVeK&(93<826X1'
        'GYe?=+LNGWJC-z#NE_wo%>2<;p(L)y&ZRn$FMDn86xaWf<Q?P*(9hHB)OT8~YhhPc*I;YMrlZgK9qq{d5q=D92%Oxgs^uymUVs?EmxYrjbk<E?'
        ';9IUNPxny-3Y<<QqEiqWnWBnH@F0pTIW7K5;&Zd4{>pBjrsp;7F9tw*o)>zp)>voD5SDlyvOl_Ptx51Yh0V$3u#(nShQd$pqVdb1bYhR$1H;WF'
        '85-4Y7dCtSuHQf!HWgAyLR)=3#s+lUjQo_koi<+vmFPn_%e_WTiTQl{J+N>)h<^h4F0`GwLGUxnb=t|nKA)dXz=iZO1ph&<^+ljNQO_nLcnW3{'
        '>`ennEvQzb;7jmtAhwk9qQ&ywvqq|(Em7Hs1sHny`hW1;7DFT?JsuhG!0bI=Y0x-Z=2hd_&ECD5tqVl<UpuHpYyJ^Dq7+r1Cj5gRR28&X`#eaa'
        't3GWE#8rS(qfVp=wUhV_9fB9q4nF^gp4=SU{&DC&Z?p+T3HxMI&w|mZxcDd(&mDh>!a_?V%AvJYA!4D8gih_tz7})HouK44aFl--!4}}#JTAHd'
        '9uv?46+oRWKaWxHWMsp=d}dy*0=N*MZ5VjjPr#T>XQP5MDciLI*1j}z&^%~ADQHWQr1g@<9=x6(mDBsdt01m}1fPK*khg=Dd{5xHKJp$gccG5H'
        '0OhLmlB8^D(hAwtgT0DV{qXW{F-*@;QWkPy?<O}D`0C^hllg71@|#GJ`~;exLdO!*!7ETDBHfncd6H8Z3$K;ki(N|#a>f`3I#jycGM)<BiNOF{'
        '3p9szYB;w+d~(GK=O>fGhKOvJN^8v9&z>a%I!H<-tdSUax|vk$iMk_eNLgt~8F&FK!U}SMChZAPhH`Sfs&71%)-9zUz-ZZ|#w}L;j(mPx|2RAr'
        'Z-<~<J)(IqEa3ZmvM0QRCnGJt3`^N90k<$fLJ3ZQ06x3!;07iIbCfb-=~f)1AP!>vE$}jQcuK&b_yC*@87OUU_!OQ45$u8Y<ppd@AdB#0RKYEv'
        'KF9u^M^)g5J5tKd^B#vJgyy233q0Y^JJ>4Sx+=in29kD@t;yV#_$1wcQ+%%=UsZ!_sKQr*fkQWbx%!Ggt=f1g-#1HQ8vbYc7UWUn@%$g+*eScI'
        '6|v5_yc3fC<|Em-Iw7~jTcpdMYkd@CRr;0vbDK}Bo^>CHXTXocwQFkIK-=2B;)r1(0*`D@Oi2`d?lYy*VX>)~D=kG^UG6&JAr1{_>wSI~(Xy&e'
        '2*;7FN>mzUbEE8+IN^&!E`he@n<3l@v51jcJ9^le9Ry?8jxC7I?6-Mc)HoDYFc%bbW}Bk?J+L)fu*(mNAIEViTMAbo9Fsp){|QMcsYb_<@kL+d'
        'ekwPnbLry+A1*>HG0eOoerNCG_(VSkc>yK7<GV2Zrdv(obkfS|eC$Q3ukvrfOJNoSBD4X7Y`%dp5$-D?jmy@vO|k1xqKIeorRuO_*@!*A45h&}'
        'L&N>KP_uPUae%I}$yz8!E2VKxsK@wnAQ^t3zPC}j8E(Wa3r{@m&(H<MU!te&yKvUiupYv+Qt(>ntjN5LlwQf>0CzDgzZlF)DV<(0DU9_k-`Ly^'
        'RR0iLdt5o_bJBO}eRdPLjHgo!DdE@%6rok<d2*iEFV|Ky0~-!)=YUNr*CldV`(y$(UpAisnP`(|2SVGxUMNK}i@794h(MiVs`!67VyY37MqaBT'
        'Hv;7uL&N;gMx%$)MH3@=&liPW8g_B3FjB`GW@6GcU>fzub^99W;5Zt#%^7Q$I>V-7xY2^u$ES0`bUWzC%1ar}EaVvEUW7ME?_`7G&8kEtc_EdY'
        '{hI_wgJIn!`58G^T`QLXVTlJWv2lkNF$_H4_p65=bYPQWh(+voY)0?Fr~KXQ{7L)kfZN!!7t(SuM)M`!30r>%!FwD9AA!o)4mhXT_fyfHgw|(c'
        'B#!ddl~CtIA_^kq$?`l~u`MDUV^_y~IbRzy$F9zI(Oiy8g7#fP6bZjAvA!s3RrNh3buq_ard7|_#Ss39ZlT5Z(oo_q7JmzVt?LEcaNL3}64%1V'
        'kG&QSen@-^R(0Jb{J;e+<0cZk#Q9U-!0&)x^8LlSz)MuA&F{|Zp}Ro%2+3}c6SqRU-WM&^1GR5{xTCGDN`BE=o#R0%qSc8rnnE3f;hg0n0#8oH'
        'rLIAvz2dmat!@fQ2*Vtt`~v7^zkUU*kEi8p95}tk-zANzy{*!Pb&5+(<3^M&24eO!tjOLB8=hjSf*y=2Hpn(@J%TjY1Bh9WB|N<|pG5B99WebN'
        'oE&xS;%=A?^ITLiwkTVUeiFLB4qa|e<#H%(#-BjpBDj*0%xZ;vh{EU;ec}au4=@?S;qKmdQ7sI~W8NnDxkmQ+E#y9cRbg`AJ@_!Fm+e8`N*63x'
        'w(vGlid%~D_#W5}DTC!9bT|0QnzjK7lw->y<&2F$2hN(NY{Sciu&>O&z_Ismg)1o_pEmXGD|dliiv^sfqvI2wMJKBLp`g%)7gE6|$+k>knojiX'
        '5Vupc^SkIxxKB@4Wjl2a=wR`t$vEJ+hLXHgFgE684bUqv7935?$16jX(57`*;&($OTy-0k>@PV=Ge-_x1h)eIBXn_W>-7o;a@Y*~F+AXY!2K8d'
        'zk(k^huQ%b9J^s?jnz1CdT|kt4LtT31|Iw|%EC3+{!0vdK0xKoN!Ht(vAM2!xiH>}UQU}(;HqH7o*A}0x_C>K^#{XRgpuBV_-EjqOmlPJz(Q(J'
        'LCXFQ1vbn_@OBiZgaOh7av&7WLLN$Vpvd&e8g{U+i(a`C#)od@wZ&CTK!T-5EWr1akQa%svXL0w&#XHH8JzS@pi}u09kEE>0Js*KdIHgT9X8Eb'
        '96b*Qq~}hrH5xzp8kl)eoD5e_RRVgLz{eTu=X<{cCzP*-oO+$!Q4hfra1CBAdPj}{EQqM4r9kb^pmESJHa0w_J=$gJh{+$5C`KxxmkF1B03QJ}'
        'e{Tge`TMMjmQ-R0^M!?J=dn7vf_@Ej2O6)oWqb*(p+&S>h&KUqJci+nPm9x-nJqD52j(nOkQW(rtC^tS5Y}LF8JA;f(V+jc5gIcIKpEd4E7(so'
        '3pvbz>cf*+fbli6abtZ;3gcF*rtENdP*nWEiE3J2ONaas&F^7(dwBSz5VsA%Z-rul#bzEhgOEd0utHF7m6hm>0xR1DDB@N~B@ec;+Bt@2gr9^-'
        '<XUKhUM7Y;M3=b+g*nCIeh95hxOjj(GAL4>r}0EV!`;POL3x3NW=2DqDMdn~8EL`el}U{1KqY#|2m&D$Xyt6i0Cnc=Nab9%0GaRmR9QLO&Ur#-'
        'tD%Mj<7=9NS?tF1oN8A=A@T*pc|Kd0n60v-1uO#<uc~KB>Ov+E30&+<r_zE)!Ev6k%6O!f+)j2v$e!yNIEw>QUxkTFP%K~>A%?_MF<J6+3f`x%'
        '741#nszEJx1FXUVub8aRaKjnaVnb{*K*@~77LmnM9H@YLS(6vC2C<vVM_HYg;MaiiM$wqOUkDmh-$(Zqd<n9sG^DO;)K`J~1-uDO;oNWut1=EP'
        'u)<wSYF9Q59%sYZ=d3tq?8nXaW$lfe?d-mzW{>~h$87m4{aIeeIh}34tF)A>A#=@9aDj@k)6cbKrYNcj2U_+nRSd6%|7L|-MR_7#ih8QrJh|8m'
        '5%h^g9H*~`rVsp)Ybo7WyolUDgDIP2Gp~|l)6lfER_jRB=-_nh3-<(DA%|)W5ASW<47EkG&7J7I$TlDwqw1j+{(WQunN&m=;<w?JKon5i%Xm=|'
        '<jILPPd=xrZC*)23yQ>DP8ZKu(~O7ns9D@G+6rnAP^2W|$<E{U6uaIzqj2WB#!H6YB2|di1}_6$z{|(fFEZv(A){U38obMM*1kcivd}7(cI=;8'
        '?Cq5;cR_pgf={=!k1Q^!Iql=~^ZVr&=7-jiWBERE$|8@N9)x8lufGHiT-LW6{81-=1RF1dK8|Uhp7Xc3iCwXF8axm2yS(Cq<GZbOtDa&SQ(t#D'
        '2U5z#z6Uq)VAr#y3pTIJ9wU>L-OvO_iR=x;%`gD|NkXiLIkjAnge<p&QWnC%NykCcVwf#o76uv^l-c0ktXy7%gO1FSd8K+7`-vA~jqk@sS!P?u'
        'GB2J|?b&3e^1(v?SHNuxmcPQl^0Ds2raqEa!QaD`pmk^pOwBSd%O;wEPpbT6bSX!J10Du!k<2h96;a1cB4ndsklD!El|yCQ7}T4oP=qgvr8+9D'
        'JwxA}jW8Iy3-D7Ivy!Slgn1^nQuDOj12jw@`-C*okU;6FB>T%4#rppP=twGb8d`=H(J6R2Lq9o2Jzr)@QZwCQf=ma<W_BJua`ZjXGwA;%HFq4Z'
        '$rkEuSsc&-+x&#$S@@qnpR;3kvSV#cQj@7Rv(`+d48pl=z9SS-Yl(Ygx3X5QiQA&)|Jpb|$A~m(zKm`8r`e>G(T2<uAoTa~be%S*QQ_#gR@Pqt'
        'M_S8@=a~V%Md#cj9)(g-^{wksB%`4P$-|9xTT}TJ_8V|o9F}>Dm)0k~z)s=qO~E}V?*UfrQ}dhRmssP6d9vm6O4+%`uA#n3Zm2EYSs70Ieh}Wt'
        'fR&2P`pA!vSQlghL~D;YF3Pi;S^4d!IPL=ux9Tj)F@mf>>gn|Q5ef`8_1+xwTw92He$4@I=+J+KpSw@(f^;XyH{dz=rr1SC+z7YQ1F$<&Aq+@C'
        '5?unPrUf<kNoL~b=iP2977ri055ldvrk%iJ5Cpo{8h@USIlw@tvV%#Q?g5$eWT~&y=(r$oJN!X3PmmkRUWE}-!O|C@*TyD&82<r=PB30Wf*dsS'
        'e(Y+Tsc*>;jnhLg^*xS$UNvQ;$UxoC;*x3@L@D4R@@<n5US>dXa19nsVd{+Eb2y;#-@qv9d}ur-=Xtd$lVv6D4|+E%WehUS$fo)wa38|l?z&O-'
        '9hj5#{3qbsbib?&i*-0O@+dg<A+F5M_D%oaF%7*QjIZJ=V2TRvR>+HgmA}Cidh?ZVk*d|KgIv_HzF0ggtlDzl9nh5by^CNwO>YXn1taoZNT&nw'
        '0G{&<YjK_sb)gVHg=;ZS<wqMYSZPIrE!~MvS`UMB8*uWt-odgDh8a(qS=@C%0!#qT&3xH}@CHSbR||>)UFxIz@lt$9sfpIp{*5)lXBwx^pEwJ$'
        '_sq3Q!~Y~JB#Ajm`AI=jcfs56rR>$xee^8!Y;G2PeL<c*Q_p({u!{S*H*u>hrNPR#z;0UjCLC1V;{UVxHq__(t?(j;2b9*62HK%-8ldi&0a5W@'
        'Msu;oE@(Q@6s?Kw3G6a^MXUNU15qUU(-6-o--2I)HMytpCNKfEV`;x1!$O?j8J~xhXPF&Dh_`SEObsL4q5ps^Q-03uW{o@p`v~;_PITkfU<C0$'
        'Sy>)1uO5v%_dBHf1w-g?rMH$Ge@ZD>-@!vm*yLDz4Y(t-we@_jbKWBIXnpig(C0pp^|eR;2tDqkta$_NR3NE5MhD_6>;~gLdimWHhF^g1@<`u-'
        'e-}f!k!fnDAISs$9>gB?Bihv6?cc<@N0zlc$t+5{XdBcAk6mEqW?lpp8bo2PV!WnyNIf5xi(D`O6^J3nv`eT8n?aPtK@Q$+3GPFF+u`@aGvI$j'
        'quA43y9=V~<4~R?4=bf*tN)I@ZabVn1=_`oM&7|VpDr`IAz2o;_UC03mSwTC-v=4)L9Ld{uQb9eUW`ve@HMy^7`zdNhNS5zjyMzbw8Rg<;ms|h'
        'pD60hcCBwGF2<GWRDz-UDaMt~PZq2k7|$;)Z)siWxAnWt6VE}@bl<%&kHZ&RuMC(T=7ITEMp?Mb<wMn+u$nA0fgQn?$05q)=w+BV;fqZ8m|I3Q'
        '(~}?WX)T|st>~;6=uGT^O>P|hpf@*F5D8P{^!$Af5lfFMeRiogkk(|ikS2jEMYdu>W|1mah~uiS%hItDW9?KDeqKd6?X~&Ni?x@8kuXX#9SwBn'
        'o8WTe^U}duu9(Lp-Gw#v1cW?u^|mM&VA{YE*ehPnrc5hA94SP3{gQeYo^3jDuFq_+bH6eSs=)iq<h;)>vi+Vv{Ve$Ny&k_M9=ide)vxfXfzKRm'
        '{xJu?iix5Dujf5Hmj<F!BKsjt_(S8SzF3wHicC@ZLpjsJ%TBjRS)u?#^f}Vm?7PB&U(dAlN!McAo$wm$^NXZljbvOCO!L3(<|pB!jBq6Kty;&4'
        'TI>Cbr`~|T!A=f3!Ob*JoUv$S^Yic}rub~gPIR%myvU42;e7ET-3ae19SdC$r4;E-h*Vg54bJ}#w1$g1juiSvEUz5D6$gKhf&LI4VTy3x6U^P8'
        '!<M^&TB_p?>@Og7{;iNyp2eTRK5^+QqIlx>A-_ZTFPm3L^|lyY>#$n)PHgRKTi7wbE14(`t#HNa^mZuLSNHjaMa{)|>dzcc`%Y(_aXE)G;ZMII'
        '+8M`M6?<k8d;KDZD!dYw%!P$aF>ZvGB<dKE3vL72kAk%9=|tp&YdZ2ur0?NR;8M|AspUy_$y>qO#so~AWR>B_k1Tj~pK-1$e?7cTrGyc!>>qmv'
        ')?cN})8|g>OEbT?2BRC`+;!634B|t1Ej)&ac`qZqjFXE7tkSNfRF0QF4YqZew9HQ6dY%wkMW4UJ;(dUM0V=`kW*P;1u3t3ycM0+>5_Hu!BV9m!'
        '@;(@hb<ePEA<wBejRCW7dD}A9s}zkYj%&20>#V(;dUA2AT;F396Lb-0@9}h4%nK~ep?vche*zI`KdNBeTN7mO4@fu+`;?9(uxKm^cB=tNHLoSq'
        ')gXDA2^<!E9E9}_g-voD<?yt$TQMS8wme*Kw}U^~qJ`F?WjN>=%-IflP<=zebNHS#FY!D8hi#!1BODE69B&R}1kyoY<4dFCU^KH`nXS{=x+(iO'
        'lAGPg|F60*d-8f76S7DvX9sr?dNZy5tmvLSw$YQzUNPr53Ua%c6&!6WtHA6KkGsX}J@;<U)aBVPXnea&XlN+yZ4_oN-usuDuUXHElN9m>>Fg_)'
        'gH}?_|FzYVjnMV>ueQY?F7|6via#<l-@!O@sG-yZtp1tS@x17nR|nZ0{(I5*$dg;t!|uz+Wgm@f8c7*aU>MCZ>cxOSG~8xlGrC~OqTbLe3iT>*'
        '?1o4#Mdd|3U4b-?vEP%S5Fv+0vMjktY2_)l88%?W!Y*s})@oYBky4I#Ml@$Qltx#utoh#3i>*kw*SDfzw6&S`0Ny|f`I1_-+tJwFO?IeBa=eM1'
        'JZO0_T+*Fr@-jw*o|>uIsndh<O?^}SxufPxoy<qC9)#T4&4<N6?SGbsExiUNE`|Sx_4=soF7<NY8BOA`dVS36sSnO+Wld#!v^NxRvdUM#f}_zW'
        ';g&Q?+o$r{qNy>onQ~Ti@(!NGp3M9es}5#!TB8v@vK=$CV^Yj217*Ni>$Ajik@P*My)Nh2Sx|d{%RaV7ez&BFb*c4@=Z#LBF)r;q)Y&f2h1)^L'
        'bF;5%1*eMHLUH;n6W2jOeSHEu%*WVwRmBy^vMi|>R&z2$Xwll{8ed7}vh&#_TFcyDP)a8*=jLT?-p9u3Wd{`&7)DH9vV5A!pbCU0$Fkx9coL2%'
        'HH?Q&(q~I&F$y(msfshIIkPHbz4@}pDw|<t&Ki6jJ}I_}X)z)807lzj9p>WfUD|Q@7zY@S>@n6J&GXC}*=F1PcfN0D(;rc1pXTTXxJQ{uvqpR$'
        '$Z?b`lAqMtyJ&Cv^6WRP4V)QQ7^#JZT*&N(t-5j@%pZH4g#*#?cGQi-NFahL?u7AJF6dWb_GS%i<DD8~1oN2N!67@?p?|P$!R_`TbW7GghU^sH'
        '3by<+moUrh3_5OxLaxwLD!V%&-g>_&79Zz{sB5VwU$i%X?_WWO?9RQ-&LPVuuX`KHhrXrL%k34g_JkmqGxj<}kslrJJq4=d_RxNP$?zeM+VHJy'
        '@c#jeN%9Z'
    )),   # 7967 places
    (16, True, (
        'c-n<md3;sXo&S7)=bU@)e(&4gOJ0(fypWfDBMAv%!WIH$5g90!$}(WBFf0R(jE-$B4YCOsHp9M%L@9!7silGifg;0)WdKJJRH}}SqF_PW3RP!r'
        '0?xGlGvD9&-QT-sedqpuzw^EK)zAE0{7kQUcp+(4*i~3>Rp_QJxhgs5(U|Sps%i=mnFr#*8?2pkBO~_$9Y8xwsIIE}4=|}i^(ls7lxdpZh#DvP'
        '<ESmoOojKz4fuwsm-TbXIW{HYb?zVST4NaU4l1G?$#vKYw$zRAu$x`niW2}kN&C>sqG_2cjCoSdLNoHWB9(B{1BDq=e3Mkp8$#jGCaM~Gi=Ku('
        '#@4!MX-%S!-bV;=n0;!0lKE#GR*onWRli{{%`)xRndP=?njAK);sS|gHo0irM6E&3?tTD$CXLi}k<6@3szS}F8o(QeWDUskJ%O^^jTrD5TNL2u'
        'u|Ia!Ov`v#u2Uo|wWG*R`48e3d08`wJJ4?%;(3QyQ}@;E?)s;hfAV2G$IITQ#4hBij^hi@5!pM?Dy$V4dDY2kL$Hc1!Rr(Ws!1zpm2Fnn(6p7<'
        'fS<iZ+r<aif#tNEwqPUXp!?hMNv&`<uBq*Gk)_RM6Ed0WQ=<wq`ev$3D56f)ell1bgPHGB64{33FSLz;KmIk;1MD3-O}n+n$<VCoDVe5mNvIu|'
        'yqXl=f$4LQ^Esxjrh}wuUs9-rikfMVDWz&A4AGTKZ9ZDaZhD#fzDEDZX8df%am=N>8AqwQv8tru8FmJTQQJaYRjF8}<>7hgfq0Ih`%9vI{!H}`'
        'KY^`Op9oL?P^r&IA39y8e5U398V`n6qx6wktXC)&@kf)FQTit4!alC5k1Ijb?p3=Nk3M>t9`px{px<xU$sf*Tm#rPvDYjF*$^6F8uPNIoWvJU|'
        '7Jp6k)ivXiV3OWfT5$@q#3|(j#cq41aFDK=mh?$)<67tTod%g6dk*_>5HIppk$;Oy*XcZ-xkrgaeHWRCS$(%+KiAEiv+(<C=Cj`VDIB7YFtagS'
        'Qv9WL!`LLI4&EqCYdxj+=r*6tqK3h1S&R53KBgB)*orU=MJOz!9AvXGp}vhTAopGFK81jD-%GF?5<k5=%SpF0%6k^uzVv2xo^<V9ma18$r@sg_'
        'D={Ax??Xs0%#PuCKD>AQCcT4&7*TZvMOI?c6ADuTp|q;~*okNH9&+b-5j#UtmSj}qX~@%+^het_CeX|yi8fu{G)`bj$ywuN+Ar**bOx93z&m0t'
        '+l{<?1B#+(|3G3Fwy;xJ#Tqjz|3aV0KfwAg_Lg!;`G(fW8~hq$egDEG^PoYj#q<f!GHC1^N$(&qe)_}HULM!};AJd>QB!FaPO_^0#jL4t25%x='
        'H!R&;%anITR8`$KBKmeFrXtG|Hy?i709<4!Dnf`D4|m#d%s2zPvtm2%?70fczs|Mu3WSyuxy1iOt2l)n$NF#IX4LEP>hvYNAo(`)Jp<n&ME9~l'
        'eV}K>4VKs;0#_+;lEQC5ME+Nz(P%s-mcnS~A81#^R$A@ekT)Y#izA|0%e;<>ij;QnJ>>6WwcF_XG5tw7B-O?OVP8>R+V2e+Qkp$yKBu(6xdYef'
        'UQ~S!_x%BH(cQnI>sX3lXaNT1WEWKYILEv}-)qL$9IiWuF#3<s#a=w(_Xj+<=c$Ev^<1FHp&i$^`3bC{4R`_0dQ5G>3DUVMB9zu4h)a1ASLqex'
        '&OAx4+UB0<7rF=t?jPF*)3mp7&2S64eT7k{`4yN-wX>Ne$~~v)La}nH{*A^TL;r^cHYw{VFlHfkF#j&Pfc2P-SSr+QNQvDvyx%Wy*Lx(=#;5k-'
        'DU{}St-Gh^bFk{iOQBb#V$0A<eXX*IX~TaI*WyOac5lCiVQGUr7hAnUXE4xIrl}wB*lZSVBX4EXi^VHqj`F0q?-ts$ardsJ4@kc#tZr%EA>rP_'
        '=P;s|F`H{-(qP<#jL5JjzZQB%yZDr9CidD$6Dr61v!tQFijkSe=rA5S%TiT~sfKw8Ub_JsXt$#8L+v*0p1=zjW*T$ZZz;M{T_}ek`+*(IeF?c)'
        '$32QUZVtReYLl@7A4AofmV<*a(W#vtz_*~=hH-9^ht9D7F36(;V%+ZRP2MDmSCs#2Un5>|UZEx}{U5cC$;U2LednnoWrI~0sX;YXQ@*CDhNfwS'
        'YUK&t_Nm%k|4B86p@g1CRXeG7@F|`WeUi$*qu%!!2HoX1LSuXN8#FrDiav|UFyF;Nc?dy<(Ny^n|Is(v27KY0jWZOuf3YSegejd;P<TG8L{<8L'
        '{B|IB4(O2<YZX>vnNm2qPL=JLuniPtb(GKknIbGiA2IoRZ6V)*b;^Fa#^zx@nP#qOu3%9weh<)}XxxW5N3HJH$k{^b2>(ANE<lX>0*_;s{2gt>'
        'h=c67@$KV$f_2}IHh;gPBDow@we=0%`}OG6IG}Nn430vNNel2AcRlV{0c_;AkT5@{LwqetozzQUx}MBGU@u|U*|ZbNO3bup)XQaj9ZzfV;?tc&'
        'p^>HGO_0)@zK7P5>6%VsymSNIqiQ2}XN*0M{2o*O{^2&Zm@eXJZ00LaryFljc?(|!o|z@$SD7*w>QVX)*E_;Vd?{qH-KF%g0Y6zvg_@&w?=Fu}'
        '_?N8DB5v<Ps%sbRG?vI<pjJGTC~>c|c8pQ4(EC7>YF+>`u!p%$_G9g;RbYvqTN#$zD{$6hXY;p&`wI(Z?ga{S=iQE}kiW=Vlo4r+aw|$iwhWmC'
        '(2$Q!B#KIc)jrqEO{Jr6?P7S9^Vlf#Tm~<OkckK$fa1lV0&B7>;093An2$@e(qrg&AgnMoAf<9#Yh@eM9NRl+z4w=xgfCAb!!sd?Oo_0CguGLd'
        '5>eM5i3SjK;6up1ZM}(O-ngKRLV<wYQ9Oor9OS6TmFS`(sluByTSrnywnVzuJLGuBx9#<`O;!5RhDc=f@)iyHv4^k3YEY?{##BrP5pRLoUwaSY'
        '43E!4{N6#X9V<$v*AEJp_vd<S7%#BKA3@>@4<?4Tva(>#d=!+fXT`lk34iWfbh%1>OI@WRGVqLTSLdfDey_1tpMud{OO&#z;(^)aennNnsufe+'
        'sA}5g8Voi)zOtQSN3|Tk+>B{ig^6AnfeseaZ9A@27i51;x^(2k!ox__L^IqO#<Qr;9+XVaF7Fm_#_1X6O-66y0WQ+{2qpR=xXHz8@S&VH@*AA5'
        '*LM*YE*IB0A10a<#XH`0ZtxZeQO89iKLRc|Z)fQNev7!xuYtD_=P@oG;bJk|pqtbAdKRG9=sOSV(Z_nO!(Z1eX4Dv;h2oMdFRLS7vL|RghVQ3O'
        'kVe~)zmR_Q-6^)vatI?w$WoH!H}Rd;xr`jj^H||^_SY?6dHv>e+&${utX1Mqf$WTlI}lc8F8-SZR#SWdk&n81I^>T1R!91?>0ZA>Yp@7IW>|_&'
        'KBKb2^2R%k>GYs3Mi(led{0BETx#-0RNv7a-e0O7P~iLMZ`RsRmC{Z{r+tV-kKtT>hqlvM8pNgsZ=lCB=6<q0x>WO?cNQeB!2da7X<0XU%_455'
        '++*}Al~yZCc~!quUe)k1CB^0U_l-uAW3nb@^-5}2#cAO%J)<C!RTNEBrsc(W@3PX;!CF#FF{3eW2}T5SLcU>XX1{S=@}q@A%CjP39ToXvESEQX'
        'T(Sb;ADM|9U8Yq3n4yaiv85i(REJu_tEZ*M<`A<Te{42oW`=qzo6rL7HI&qGCnPFH{f;M9yP;_(OUj0TsxG3^8}b!x3*<B-n{p>dhJ-RgsmdU8'
        '3xe$Lf-ICZCdlf->?=mWAza2QdTTPI53TEeT^G{WNm5+kJNdKT_lA*Axet27vqEKIwu?r$;*ehWB#vYBD({QS`*lpyLO#P%4J*TR4AVZU8G8S#'
        'EUv3N;S2ZzPN1XO3E6Lws(Zv#3+w+8U%V6l15zyI`2'
    )),   # 3028 places
    (8, False, (
        'c-m`Qrp*We%UKv1*_aqlvw?YY^%xOgmm~+r*)C>A#<NU}Gs3|_4;C>>GqG{7G6Qun0%ewR)H2N$W`O~wyG%fEfpG#O>rW+qW(W}CVP@v%XBGnT'
        'rJ0%KfFk^&Kt3~69w-h{Aq3%x^1xUiQ7}^i$^{Y9JRlXKoDhZlPy{tz2w^DPaF|(~Ffq2DEI-&mUOB_UhzyvnBXO9ov&>;)X66E;?4X6*K(XT!'
        '84s|pV*&u?RUIt'
    )),   # 285 places
    (16, False, (
        'c-q^$O1ra@5e~MVVM1^q%)KmNYBEHO9YlyRA^~PNtJj-pputCG78poi!3VY=>*4~FlNgBs9N-{m?FF$<iZU|FGC_li4NNgHvavF*;ow9DNI}{s'
        '40pjJkexuGvq0PkF@gyanm}rvGB+DDGcO-AGczX(h~(u45<L7sLIA{NW@ZPADzLzn@USSbfHZNk=z~cqW@Z&RW@e}uoaBKr5k^BTKo<zq04mh_'
        '3yJ-QEYP5O&4eRdPO?B5{ErzKPq84SAZ9d`6Cx07J*M08Gv$Gd#W3wlSs8bts#gHw5+we7M#d&)0ALm)cK'
    )),   # 661 places
)


def lists():
    """[(what is added, True for an instruction, [addresses])]"""
    result = []
    for by, code, text in PACKED:
        places, address, number, shift = [], 0, 0, 0
        for b in zlib.decompress(base64.b85decode(text)):
            number |= (b & 127) << shift
            shift += 7
            if b < 128:
                address += number * 4
                places.append(address)
                number = shift = 0
        result.append((by, code, places))
    return result
