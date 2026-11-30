/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __USB4_QCOM_H__
#define __USB4_QCOM_H__

#include <linux/reset-controller.h>

#define NUM_CLKS			9
#define NUM_MUX_CLKS			5
#define MUX_CLK_PHY_RX0			1
#define MUX_CLK_PHY_RX1			2
#define MUX_CLK_DP0			3
#define MUX_CLK_DP1			4

#define NUM_MISC_RESETS			8

/*
 * Each state implies what may be touched:
 * OFF:    nothing is clocked
 * IDLE:   router clocked off XO, uC running
 * LINK:   PHY in USB4/TBT mode and owned by us, RX clocks sourced from it
 * ASLEEP: COMPLETE_SLEEP acked, uC and clocks off
 */
enum qcusb4_hw_state {
	QCUSB4_OFF,
	QCUSB4_IDLE,
	QCUSB4_LINK,
	QCUSB4_ASLEEP,
};

/* What the Type-C side last asked for, consumed by the reconcile work */
struct qcusb4_link_req {
	bool usb4;
	enum typec_orientation orientation;
	enum tbt_phy_submode phy_submode;
	bool active_cable;
	bool cable_legacy_tbt3;
	unsigned int cable_max_gen;
};

struct qcom_usb4 {
	struct tb_nhi nhi;

	/*
	 * The USB4 PHY acts as a clocksource to parts of the router - it may only be disabled
	 * after we receive FW_MSG_DISCONNECT or FW_MSG_SLEEP_DONE and must be re-enabled prior
	 * to attempting any link establishment or maintenance operations.
	 */
	struct phy *phy;
	struct typec_mux_dev *typec_mux;
	struct typec_switch_dev *typec_sw;
	u32 chip_serial_no;
	u8 instance_idx;
	const struct qcom_usb4_match_data *match_data;

	int fw_ev_irq;
	int ring_irq;
	int pcieap_irq;

	/* Shadowed standard registers */
	void __iomem *router_cs;

	/* Implementation-specific registers */
	void __iomem *lane0_cs;
	void __iomem *pcie_cfg;
	void __iomem *port_group;
	void __iomem *router_cfg;
	void __iomem *sideband;
	void __iomem *uc_per;
	void __iomem *uc_ram;
	size_t uc_ram_size;
	void __iomem *usb_cfg;
	void __iomem *cfg;
	void __iomem *pcie_ap;
	struct dev_pm_domain_list *usb4_pd;
	struct dev_pm_domain_list *pcie_pd;
	struct device_link *pcie_pd_link;

	/* USB4_MODE toggle in TCSR */
	struct regmap *tcsr_usb4_mode;
	unsigned int tcsr_args[2];

	struct clk_bulk_data clks[NUM_CLKS];
	struct clk_bulk_data mux_clks[NUM_MUX_CLKS];
	struct clk *hrr_clk;

	struct reset_control *core_reset;
	struct reset_control *usb_pipe_reset;
	struct reset_control_bulk_data misc_resets[NUM_MISC_RESETS];
	struct reset_controller_dev rcdev;
	/* Protects mmio_ok and pcie_rst_asserted */
	struct mutex rst_lock;
	/* Set while the registers backing rcdev are clocked */
	bool mmio_ok;
	/* Last level requested through rcdev, replayed when the router comes back */
	bool pcie_rst_asserted;
	/* Last PERST# level requested through rcdev, replayed when the router comes back */
	bool pcie_perst_asserted;

	struct pinctrl *pinctrl;
	struct pinctrl_state *pinctrl_active;
	struct pinctrl_state *pinctrl_inactive;

	u32 next_fw_ev_idx;
	struct qcom_usb4_fw_events *fw_events_buf;
	u16 fw_ev_total_entry_num;
	u16 fw_ev_entry_size;
	u32 fw_ev_ring_size;
	void __iomem *fw_ev_rb_base;

	/* Serializes all state transitions, protects current_state and sleep_from */
	struct mutex state_lock;
	enum qcusb4_hw_state current_state;
	/* The state ASLEEP was entered from, i.e. whether the PHY is still ours */
	enum qcusb4_hw_state sleep_from;

	/* Protects desired_state and reconcile_enabled */
	struct mutex typec_lock;
	struct qcusb4_link_req desired_state;
	bool reconcile_enabled;

	/* Protects uc_online and serializes FW commands */
	struct mutex uc_cmd_lock;
	/* Set while the uC accepts commands */
	bool uc_online;

	struct completion disconnect_acked;
	struct completion sleep_acked;
	struct completion sleep_ready;

	struct workqueue_struct *wq;
	struct work_struct reconcile_work;
	/* Cable properties of the current link, valid in LINK (and ASLEEP from LINK) */
	struct qcusb4_link_req link;
	/* In LINK: the FW was already told about the disconnect by WAKEUP(CBL_DIS) */
	bool link_fw_gone;

	/*
	 * The tunnelled PCIe root complex, a child node that is a device only
	 * while a USB4 link (and so a possible PCIe tunnel) exists.
	 */
	struct device_node *pcie_np;
	struct platform_device *pcie_pdev;
	struct delayed_work pcie_work;
	struct notifier_block pcie_nb;
	struct mutex pcie_lock;
	bool pcie_link;
	unsigned int pcie_attempts;

	/* Registers that need manual save-restore */
	u32 router_cs_1_val;
	u32 router_cs_5_val;
	u32 lane0_cs_19_val;
	u32 last_lfps_state;
};

struct qcom_usb4_router_instance_data {
	u32 mmio_base;
	bool usb4v2_capable;
};

struct qcom_usb4_match_data {
	const struct qcom_usb4_router_instance_data * const entries;
	const unsigned int num_entries;
	u16 drom_tid;
};

struct drom_tbt3_hdr {
	u32 crc32;
	u8 ver;
	/* Bits [15:12] are reserved */
	u16 len;
	u16 vendor_id;
	u16 model_id;
	u8 model_rev;
	u8 nvm_rev;
} __packed;

struct drom_adp_details {
	u8 adapter_number : 6;
	u8 disabled : 1;
	u8 entry : 1;
} __packed;

struct drom_entry_details {
	u8 type : 6;
	u8 res : 1;
	u8 adp_entry : 1;
} __packed;

struct drom_dp_adp_hdr {
	u8 len;
	struct drom_adp_details details;
	u16 res;
	u8 lane_adapter;
} __packed;

struct drom_vendor_hdr {
	u8 len;
	struct drom_entry_details details;
	char name[28];
	// fn: 0-2
	// 3-4 dev hi
	// 5-7 dev_low
} __packed;

struct drom_model_hdr {
	u8 len;
	struct drom_entry_details details;
	char name[15];
	// fn: 0-2
	// 3-4 dev hi
	// 5-7 dev_low
} __packed;

struct drom_product_hdr {
	u8 len;
	struct drom_entry_details details;
	u16 usb_spec_ver;
	u16 vendor_id;
	u16 product_id;
	u16 product_fw_rev;
	u32 tid;
	u8 product_hw_rev;
} __packed;

struct drom_lane_adp_hdr {
	u8 len;
	struct drom_adp_details details;
	u8 dual_lane;
	u8 secondary_adapter;
	u8 res[4];
} __packed;

struct drom_pcie_adp_hdr {
	u8 len;
	struct drom_adp_details details;
	u8 bus_func;
} __packed;

struct drom_tmu_hdr {
	u8 len;
	struct drom_entry_details details;
	u8 mode;
} __packed;

struct qcom_usb4_drom {
	u8 crc8;
	u64 uuid;
	struct drom_tbt3_hdr tbt3;
	struct drom_dp_adp_hdr dp0;
	struct drom_dp_adp_hdr dp1;
	struct drom_vendor_hdr vendor;
	struct drom_model_hdr model;
	struct drom_product_hdr product_descriptor;
	struct drom_lane_adp_hdr lane0;
	struct drom_lane_adp_hdr lane1;
	struct drom_pcie_adp_hdr pcie;
	struct drom_tmu_hdr tmu;
} __packed;

#endif
