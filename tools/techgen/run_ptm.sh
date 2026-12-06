#!/bin/bash
# PIMID 1.14 WS1 S3: measure every PTM card the device tables are built from (Xyce in PATH as Xyce or ~/.local/pimid-xyce)
cd "$(dirname "$0")"   # cards in ./cards/ptm (PTM, mec.umn.edu/ptm; not shipped: derived numbers only), converted for Xyce (BSIM-CMG level 72 -> 107, TNOM 300.15 read as 27 C, the duplicate bulkmod removed; BSIM4 cards as they are)
C=cards/ptm
m() { echo "== $1"; nice -n 19 python3 measure.py "${@:2}" 2>&1 | tail -4 | grep -v "^wrote"; rm -rf /tmp/techgen_*; }
# PTM-MG: fin pitch from each card, Weff = 2 Hfin + Tfin
m mg14hp $C/mg14hp_x.lib n14hp.json --vdd 0.8 --l 18e-9 --fpitch 0.032 --weff 56e-9 --flavours hp:mg14hp_n:mg14hp_p
m mg14l  $C/ptmmg14_lstp_x.lib n14l.json --vdd 0.8 --l 18e-9 --fpitch 0.032 --weff 56e-9 --flavours lstp:mg14l_n:mg14l_p
m mg10hp $C/mg10hp_x.lib n10hp.json --vdd 0.75 --l 14e-9 --fpitch 0.028 --weff 50e-9 --flavours hp:mg10hp_n:mg10hp_p
m mg10l  $C/mg10l_x.lib n10l.json --vdd 0.75 --l 14e-9 --fpitch 0.028 --weff 50e-9 --flavours lstp:mg10l_n:mg10l_p
m mg7hp  $C/ptm7_x.lib n7hp.json --vdd 0.7 --l 11e-9 --fpitch 0.022 --weff 42.5e-9 --flavours hp:ptm7_n:ptm7_p
m mg7l   $C/mg7l_x.lib n7l.json --vdd 0.7 --l 11e-9 --fpitch 0.022 --weff 42.5e-9 --flavours lstp:mg7l_n:mg7l_p
# PTM bulk: per um of W, Vt at 100 nA x W/L
m p22hp $C/ptm22_hp_x.lib n22hp.json --vdd 0.8 --l 22e-9 --planar-w 1 --flavours hp:p22hp_n:p22hp_p
m p22lp $C/ptm22_lp_x.lib n22l.json --vdd 0.95 --l 22e-9 --planar-w 1 --flavours lstp:p22lp_n:p22lp_p
m p32hp $C/ptm32_hp_x.lib n32hp.json --vdd 0.9 --l 32e-9 --planar-w 1 --flavours hp:p32hp_n:p32hp_p
m p32lp $C/ptm32_lp_x.lib n32l.json --vdd 1.0 --l 32e-9 --planar-w 1 --flavours lstp:p32lp_n:p32lp_p
m p45hp $C/ptm45_hp_x.lib n45hp.json --vdd 1.0 --l 45e-9 --planar-w 1 --flavours hp:p45hp_n:p45hp_p
m p45lp $C/ptm45_lp_x.lib n45l.json --vdd 1.1 --l 45e-9 --planar-w 1 --flavours lstp:p45lp_n:p45lp_p
m p65 $C/ptm65_x.lib n65hp.json --vdd 1.1 --l 65e-9 --planar-w 1 --flavours hp:p65_n:p65_p
m p90 $C/ptm90_x.lib n90hp.json --vdd 1.2 --l 90e-9 --planar-w 1 --flavours hp:p90_n:p90_p
echo done
