# Preserved source provenance

- CPR v16: `20261219-cpr3-gfx-v16-0-34de6f321794@oss.qualcomm.com`,
  patches 19–33 (common/CPRh), 49–50 (OSM), 67–69 (SDM660 DT/thermal).
  <https://lore-kernel.gnuweeb.org/linux-arm-msm/20261219-cpr3-gfx-v16-0-34de6f321794@oss.qualcomm.com/T/>
- SAW series: `20261019-fix-qcom-saw-v1-0-9c7ba3fc2493@oss.qualcomm.com`.
  <https://lore.kernel.org/linux-arm-msm/20261019-fix-qcom-saw-v1-0-9c7ba3fc2493@oss.qualcomm.com/>
  Silver AVS fix `2fe8c4fa0ae7787e81d3737854ae4ae2c892bd95`;
  skip missing sequence `25e50bd0fcfb3a53fd505460d87bf67c21da176e`.
- Unmodified upstream CPRh source SHA256:
  `1ef50a58f7c5a86975ae518710f57529070ee0ab7b58edc494eb737dc76f61a4`.
- Unmodified upstream OSM source SHA256:
  `0446be5d193878b122bc572985808da8c4509eeab7b052700646ff69b05c81e1`.
- Official GKI Image SHA256:
  `591099f5c5048bb84c5d3e102bee99f0857216db743d84e1ddaa7b6ef8c272fd`.

Compatibility changes for 6.12 include devm_kcalloc, the 6.12 genpd attach
signature, SMEM SoC-version reading and explicit OPP required-device binding.
Board changes add the shared staged transition guard and cpufreq correctness
fixes described in README. CPU voltage/corner values remain calibrated from
the hardware fuses and the upstream SDM660 tables. No old WALT code is added.
