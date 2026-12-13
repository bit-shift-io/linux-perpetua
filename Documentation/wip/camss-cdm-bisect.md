## 2026-12-13: #74 second-round CDM/VFE black frames, bisect

Second-round camss files (tree 3e1c0016ad75) built into the integration
tree, main camera (imx363) preview checked for mean/std and SMMU faults.
Files kept in ~/luma-barbet-work/camss-v2-bisect/.
- v2 as is, and with the full VFE global reset (no global_reset_keep): black, faults.
- v2 + CDM runtime PM taken from probe and never dropped: frames OK, 0 faults
  (also OK with a CDM reset forced at every session).
- v2 + CDM PM taken in vfe_get() before the VFE powers: black.
- v2 + device link camss->CDM (DL_FLAG_PM_RUNTIME): black; GDSC off at idle.
- same + one resume/suspend of the CDM at probe: black.
- Pinning titan_top_gdsc on (cci power/control=on) and the CDM on
  (power/control=on) after boot: still black.
- Clock tree mid-stream identical working vs failing (rates, enables).
- VFE0 and CSID0 registers mid-stream identical working vs failing; only
  the CDM ring address differs. Faults: SID 0x880 (IFE) writes to IOVA 0.
Conclusion so far: it works only if TITAN_TOP_GDSC (via the CDM) stays on
from CDM probe onward; once the domain has powered off after boot, the
VFE writes to IOVA 0 even with identical register state. Not yet found:
what the power collapse loses (candidates: CAMNOC state, the HF TBU/SMMU
path behind the camnoc, something else outside the dumped VFE/CSID/CDM
ranges; reading 0xac40000+0x8000 hung the bus and rebooted the phone).
Ultrawide (imx481) gets no frames on integration boot-25 too (v1 code,
sensor streams over I2C); hog pins ruled out. Unexplained.
Phone left on boot-25 (devices23).
