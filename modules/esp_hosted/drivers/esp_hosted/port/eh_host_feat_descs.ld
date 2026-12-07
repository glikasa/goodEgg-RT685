/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * EH_HOST_FEAT_REGISTER() places feature descriptors in section
 * "eh_host_feat_descs"; eh_host_auto_init walks them between these bounds.
 */

SECTION_PROLOGUE(eh_host_feat_descs,,)
{
	. = ALIGN(4);
	_eh_host_feat_descs_start = .;
	KEEP(*(eh_host_feat_descs))
	_eh_host_feat_descs_end = .;
} GROUP_LINK_IN(ROMABLE_REGION)
