/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
/*
 * Resets a Qualcomm USB4 host router provides to the PCIe root complex whose
 * tunnel it carries.
 */

#ifndef _DT_BINDINGS_RESET_QCOM_GLYMUR_USB4_H
#define _DT_BINDINGS_RESET_QCOM_GLYMUR_USB4_H

/* Holds the router's side of the root complex's pipe interface. */
#define QCOM_GLYMUR_USB4_PCIE_PIPE	0
/* PERST# of the tunnelled link, passed on by the router. */
#define QCOM_GLYMUR_USB4_PCIE_PERST	1

#endif
