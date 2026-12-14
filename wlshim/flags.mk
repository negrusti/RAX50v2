# Broadcom's hnd WLFLAGS for the 63178 NIC build (WL_SHIM_ABI.md 3.2) + shim overrides
G := $(src)/gpl
WLFLAGS := -DBCM943217ROUTER_ACI_SCANMORECH -DBPHY_DESENSE -DWL_EXPORT_CURPOWER -DWL_BAND6G -DPPR_API \
  -DBCM_DMA_CT -DBCM_DMA_INDIRECT -DBCMDBG_TRAP -DBCMECICOEX -DBAND2G= -DBAND5G= -DBAND6G= -DBCMNVRAMR \
  -DPKTFREE_NEW_API_AVAIL -DPHY_HAL -DTX_STATUS_MACTXS_BYTES=32 -DBCMCRYPTO_COMPONENT -DWL_REG_SIZECHECK \
  -DWL_PS_SCB_TXFIFO_BLK \
  -DBCMDRIVER -Dlinux -DBCA_HNDROUTER -DBCA_HNDNIC -DBCM_AWL -DBCM_WFD -DPKTC -DPKTC_TBL -DBCM_BLOG \
  -DBCM_NBUFF -DBCM_NBUFF_PKT -DCONFIG_BCM_WLAN_16BIT_STATION_CHAIN_IDX_SUPPORT -DBULK_PKTLIST \
  -DBCM_PKTFWD -DSTS_FIFO_RXEN -DBPM_BULK_FREE -DBCM_SKB_FREE_OFFLOAD
WLINC := -I$(src)/include -I$(G)/src/include -I$(G)/src/shared -I$(G)/src/shared/bcmwifi/include \
  -I$(G)/components/proto/include -I$(G)/components/wlioctl/include -I$(G)/components/math/include \
  -I$(G)/components/bcmcrypto/include
# GPL vendor code: keep the noise down, it is not ours to fix
WLWARN := -Wno-error -Wno-missing-prototypes -Wno-missing-declarations -Wno-unused-variable \
  -Wno-unused-but-set-variable -Wno-implicit-fallthrough -Wno-sign-compare -Wno-format \
  -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast -Wno-unused-function -Wno-declaration-after-statement \
  -Wno-address-of-packed-member -Wno-array-bounds -Wno-stringop-overflow -Wno-misleading-indentation \
  -Wno-strict-prototypes -Wno-old-style-declaration -Wno-enum-conversion -Wno-unused-const-variable \
  -Wno-type-limits -Wno-missing-field-initializers -Wno-packed-not-aligned -Wno-dangling-pointer
