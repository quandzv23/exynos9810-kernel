#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <soc/samsung/ect_parser.h>

#include "cmucal.h"
#include "vclk.h"
#include "ra.h"
#include "acpm_dvfs.h"
#include "asv.h"

#define ECT_DUMMY_SFR	(0xFFFFFFFF)
unsigned int asv_table_ver = 0;
unsigned int main_rev;
unsigned int sub_rev;

static bool vclk_rate_is_enabled(struct vclk *vclk, unsigned int rate)
{
	void *dvfs_block;
	struct ect_dvfs_domain *dvfs_domain;
	bool has_enabled_level = false;
	int i;

	if (!vclk || !rate)
		return false;

	dvfs_block = ect_get_block("DVFS");
	if (!dvfs_block)
		return true;

	dvfs_domain = ect_dvfs_get_domain(dvfs_block, vclk->name);
	if (!dvfs_domain || !dvfs_domain->list_level ||
	    dvfs_domain->num_of_level <= 0)
		return true;

	if ((vclk->min_freq && rate < vclk->min_freq) ||
	    (vclk->max_freq && rate > vclk->max_freq))
		return false;

	for (i = 0; i < dvfs_domain->num_of_level; i++) {
		if (dvfs_domain->list_level[i].level_en) {
			has_enabled_level = true;
			break;
		}
	}

	/* ECT tables without enable flags retain their original OPP list. */
	if (!has_enabled_level)
		return true;

	for (i = 0; i < dvfs_domain->num_of_level; i++) {
		if (dvfs_domain->list_level[i].level == rate)
			return !!dvfs_domain->list_level[i].level_en;
	}

	return false;
}

static struct vclk_lut *get_lut(struct vclk *vclk, unsigned int rate)
{
	int i;

	for (i = 0; i < vclk->num_rates; i++)
		if (rate >= vclk->lut[i].rate &&
		    vclk_rate_is_enabled(vclk, vclk->lut[i].rate))
			break;

	if (i == vclk->num_rates)
		return NULL;

	return &vclk->lut[i];
}

static unsigned int get_max_rate(unsigned int from, unsigned int to)
{
	unsigned int max_rate;

	if (from)
		max_rate = (from > to) ? from : to;
	else
		max_rate = to;

	return max_rate;
}

static void __select_switch_pll(struct vclk *vclk,
				unsigned int rate,
				unsigned int select)
{
	if (vclk->ops && vclk->ops->switch_pre)
		vclk->ops->switch_pre(vclk->vrate, rate);

	if (vclk->ops && vclk->ops->switch_trans && select)
		vclk->ops->switch_trans(vclk->vrate, rate);
	else if (vclk->ops && vclk->ops->restore_trans && !select)
		vclk->ops->restore_trans(vclk->vrate, rate);
	else
		ra_select_switch_pll(vclk->switch_info, select);

	if (vclk->ops && vclk->ops->switch_post)
		vclk->ops->switch_post(vclk->vrate, rate);
}

static int transition_switch(struct vclk *vclk, struct vclk_lut *lut,
			     unsigned int switch_rate)
{
	unsigned int *list = vclk->list;
	unsigned int num_list = vclk->num_list;

	/* Change to swithing PLL */
	if (vclk->ops && vclk->ops->trans_pre)
		vclk->ops->trans_pre(vclk->vrate, lut->rate);

	ra_set_clk_by_type(list, lut, num_list, DIV_TYPE, TRANS_HIGH);

	__select_switch_pll(vclk, switch_rate, 1);

	ra_set_clk_by_type(list, lut, num_list, MUX_TYPE, TRANS_FORCE);
	ra_set_clk_by_type(list, lut, num_list, DIV_TYPE, TRANS_LOW);

	vclk->vrate = switch_rate;

	return 0;
}

static int transition_restore(struct vclk *vclk, struct vclk_lut *lut)
{
	unsigned int *list = vclk->list;
	unsigned int num_list = vclk->num_list;

	/* PLL setting */
	ra_set_pll_ops(list, lut, num_list, vclk->ops);

	ra_set_clk_by_type(list, lut, num_list, DIV_TYPE, TRANS_HIGH);

	__select_switch_pll(vclk, lut->rate, 0);

	ra_set_clk_by_type(list, lut, num_list, MUX_TYPE, TRANS_FORCE);
	ra_set_clk_by_type(list, lut, num_list, DIV_TYPE, TRANS_LOW);
	if (vclk->ops && vclk->ops->trans_post)
		vclk->ops->trans_post(vclk->vrate, lut->rate);

	return 0;
}

static int transition(struct vclk *vclk,
		      struct vclk_lut *lut)
{
	unsigned int *list = vclk->list;
	unsigned int num_list = vclk->num_list;

	ra_set_clk_by_type(list, lut, num_list, DIV_TYPE, TRANS_HIGH);
	ra_set_clk_by_type(list, lut, num_list, PLL_TYPE, TRANS_LOW);
	ra_set_clk_by_type(list, lut, num_list, MUX_TYPE, TRANS_FORCE);
	ra_set_clk_by_type(list, lut, num_list, PLL_TYPE, TRANS_HIGH);
	ra_set_clk_by_type(list, lut, num_list, DIV_TYPE, TRANS_LOW);

	return 0;
}

static bool is_switching_pll_ops(struct vclk *vclk, int cmd)
{
	int i;

	if (!vclk->switch_info)
		return false;

	if (cmd != ONESHOT_TRANS)
		return true;

	for (i = 0; i < vclk->num_list; i++) {
		if (IS_PLL(vclk->list[i]))
			return true;
	}

	return false;
}

static int __vclk_set_rate(unsigned int id, unsigned int rate, int cmd)
{
	struct vclk *vclk;
	struct vclk_lut *new_lut, *switch_lut;
	unsigned int switch_rate, max_rate;

	if (!IS_VCLK(id))
		return ra_set_rate(id, rate);

	vclk = cmucal_get_node(id);
	if (!vclk || !vclk->lut)
		return -EVCLKINVAL;

	if (IS_DFS_VCLK(id) || IS_COMMON_VCLK(id))
		new_lut = get_lut(vclk, rate);
	else
		new_lut = get_lut(vclk, rate / 1000);

	if (!new_lut)
		return -EVCLKINVAL;

	if (is_switching_pll_ops(vclk, cmd)) {
		switch_lut = new_lut;
		switch_rate = rate;
		if (is_oneshot_trans(cmd)) {
			max_rate = get_max_rate(vclk->vrate, rate);
			switch_rate = ra_set_rate_switch(vclk->switch_info,
							 max_rate);
			switch_lut = get_lut(vclk, switch_rate);
			if (!switch_lut)
				return -EVCLKINVAL;
		}
		if (is_switch_trans(cmd))
			transition_switch(vclk, switch_lut, switch_rate);
		if (is_restore_trans(cmd))
			transition_restore(vclk, new_lut);
	} else if (vclk->seq) {
		ra_set_clk_by_seq(vclk->list,
				  new_lut,
				  vclk->seq,
				  vclk->num_list);
	} else {
		transition(vclk, new_lut);
	}

	vclk->vrate = rate;

	return 0;
}

int vclk_set_rate(unsigned int id, unsigned long rate)
{
	int ret;

	ret = __vclk_set_rate(id, rate, ONESHOT_TRANS);

	return ret;
}

int vclk_set_rate_switch(unsigned int id, unsigned long rate)
{
	int ret;

	ret = __vclk_set_rate(id, rate, SWITCH_TRANS);

	return ret;
}

int vclk_set_rate_restore(unsigned int id, unsigned long rate)
{
	int ret;

	ret = __vclk_set_rate(id, rate, RESTORE_TRANS);

	return ret;
}

unsigned long vclk_recalc_rate(unsigned int id)
{
	struct vclk *vclk;
	int i, ret;

	if (!IS_VCLK(id))
		return ra_recalc_rate(id);

	vclk = cmucal_get_node(id);
	if (!vclk)
		return 0;

	if (IS_DFS_VCLK(vclk->id) ||
	    IS_COMMON_VCLK(vclk->id) ||
	    IS_ACPM_VCLK(vclk->id)) {
		for (i = 0; i < vclk->num_rates; i++) {
			ret = ra_compare_clk_list(vclk->lut[i].params,
						  vclk->list,
						  vclk->num_list);
			if (!ret) {
				vclk->vrate = vclk->lut[i].rate;
				break;
			}
		}

		if (i == vclk->num_rates) {
			vclk->vrate = 0;
			pr_debug("%s:%x failed\n", __func__, id);
		}
	} else {
		vclk->vrate = ra_recalc_rate(vclk->list[0]);
	}

	return vclk->vrate;
}

unsigned long vclk_get_rate(unsigned int id)
{
	struct vclk *vclk;

	if (IS_VCLK(id)) {
		vclk = cmucal_get_node(id);
		if (vclk)
			return vclk->vrate;
	}

	return 0;
}

int vclk_set_enable(unsigned int id)
{
	struct vclk *vclk;
	int ret = -EVCLKINVAL;

	if (IS_GATE_VCLK(id)) {
		vclk = cmucal_get_node(id);
		if (vclk)
			ret = ra_set_list_enable(vclk->list, vclk->num_list);
	} else if (IS_VCLK(id)){
		ret = 0;
	} else {
		ret = ra_set_enable(id, 1);
	}

	return ret;
}

int vclk_set_disable(unsigned int id)
{
	struct vclk *vclk;
	int ret = -EVCLKINVAL;

	if (IS_GATE_VCLK(id)) {
		vclk = cmucal_get_node(id);
		if (vclk)
			ret = ra_set_list_disable(vclk->list, vclk->num_list);
	} else if (IS_VCLK(id)){
		ret = 0;
	} else {
		ret = ra_set_enable(id, 0);
	}

	return ret;
}

unsigned int vclk_get_lv_num(unsigned int id)
{
	struct vclk *vclk;
	int lv_num = 0;

	vclk = cmucal_get_node(id);

	if (vclk && vclk->lut)
		lv_num = vclk->num_rates;

	return lv_num;

}

unsigned int vclk_get_max_freq(unsigned int id)
{
	struct vclk *vclk;
	int rate = 0;

	vclk = cmucal_get_node(id);

	if (vclk && vclk->lut)
		rate = vclk->max_freq;

	return rate;
}

unsigned int vclk_get_min_freq(unsigned int id)
{
	struct vclk *vclk;
	int rate = 0;

	vclk = cmucal_get_node(id);

	if (vclk && vclk->lut)
		rate = vclk->min_freq;

	return rate;
}

int vclk_get_rate_table(unsigned int id, unsigned long *table)
{
	struct vclk *vclk;
	int i;
	unsigned int nums = 0;

	vclk = cmucal_get_node(id);
	if (!vclk || !IS_VCLK(vclk->id))
		return 0;
	if (vclk->lut) {
		for (i = 0; i < vclk->num_rates; i++)
			table[i] = vclk->lut[i].rate;
		nums = vclk->num_rates;
	}

	return nums;
}

int vclk_get_rate_enable_table(unsigned int id, int *table)
{
	struct vclk *vclk;
	struct ect_dvfs_domain *dvfs_domain;
	void *dvfs_block;
	int i;
	int enabled_count = 0;

	if (!table)
		return -EINVAL;

	vclk = cmucal_get_node(id);
	if (!vclk || !IS_VCLK(vclk->id) || !vclk->lut)
		return -EVCLKINVAL;

	dvfs_block = ect_get_block("DVFS");
	if (!dvfs_block)
		return -EVCLKNOENT;

	dvfs_domain = ect_dvfs_get_domain(dvfs_block, vclk->name);
	if (!dvfs_domain || dvfs_domain->num_of_level <= 0 ||
	    (unsigned int)dvfs_domain->num_of_level != vclk->num_rates ||
	    !dvfs_domain->list_level)
		return -EVCLKINVAL;

	for (i = 0; i < dvfs_domain->num_of_level; i++) {
		if (dvfs_domain->list_level[i].level_en)
			enabled_count++;
	}

	if (!enabled_count) {
		pr_warn("%s: ECT has no enabled OPP flags; retaining all %u CAL levels\n",
			vclk->name, vclk->num_rates);
		for (i = 0; i < dvfs_domain->num_of_level; i++)
			table[i] = 1;
	} else {
		for (i = 0; i < dvfs_domain->num_of_level; i++)
			table[i] = !!dvfs_domain->list_level[i].level_en;
	}

	return dvfs_domain->num_of_level;
}

int vclk_get_bigturbo_table(unsigned int *table)
{
	void *gen_block;
	struct ect_gen_param_table *bigturbo;
	int idx;
	int i;

	gen_block = ect_get_block("GEN");
	if (gen_block == NULL)
		return -EVCLKINVAL;

	bigturbo = ect_gen_param_get_table(gen_block, "BIGTURBO");
	if (bigturbo == NULL)
		return -EVCLKINVAL;

	if (bigturbo->num_of_row == 0)
		return -EVCLKINVAL;

	if (asv_table_ver >= bigturbo->num_of_row)
		idx = bigturbo->num_of_row - 1;
	else
		idx = asv_table_ver;

	for (i = 0; i < bigturbo->num_of_col; i++)
		table[i] = bigturbo->parameter[idx * bigturbo->num_of_col + i];

	return 0;
}

unsigned int vclk_get_boot_freq(unsigned int id)
{
	struct vclk *vclk;
	unsigned int rate = 0;

	vclk = cmucal_get_node(id);
	if (!vclk || !(IS_DFS_VCLK(vclk->id) || IS_ACPM_VCLK(vclk->id)))
		return rate;

	if (vclk->boot_freq)
		rate = vclk->boot_freq;
	else
		rate = (unsigned int)vclk_recalc_rate(id);

	return rate;
}

unsigned int vclk_get_resume_freq(unsigned int id)
{
	struct vclk *vclk;
	unsigned int rate = 0;

	vclk = cmucal_get_node(id);
	if (!vclk || !(IS_DFS_VCLK(vclk->id) || IS_ACPM_VCLK(vclk->id)))
		return rate;

	if (vclk->resume_freq)
		rate = vclk->resume_freq;
	else
		rate = (unsigned int)vclk_recalc_rate(id);

	return rate;
}

static int vclk_get_dfs_info(struct vclk *vclk)
{
	int i, j;
	void *dvfs_block;
	struct ect_dvfs_domain *dvfs_domain;
	void *gen_block;
	struct ect_gen_param_table *minmax = NULL;
	struct ect_gen_param_table *offset = NULL;
	unsigned int *minmax_table = NULL;
	unsigned int *offset_table = NULL;
	int *params, idx;
	int ret = 0;
	char buf[32];

	dvfs_block = ect_get_block("DVFS");
	if (dvfs_block == NULL)
		return -EVCLKNOENT;

	dvfs_domain = ect_dvfs_get_domain(dvfs_block, vclk->name);
	if (dvfs_domain == NULL)
		return -EVCLKINVAL;

	gen_block = ect_get_block("GEN");
	if (gen_block) {
		sprintf(buf, "MINMAX_%s", vclk->name);
		minmax = ect_gen_param_get_table(gen_block, buf);
		if (minmax && minmax->num_of_col >= MINMAX_COL) {
			for (i = 0; i < minmax->num_of_row; i++) {
				unsigned int *candidate =
					&minmax->parameter[minmax->num_of_col * i];

				if (candidate[0] == asv_table_ver) {
					minmax_table = candidate;
					break;
				}
			}
		}

		if (minmax && !minmax_table)
			pr_warn("%s: no MINMAX row for ASV version %u; using DVFS/ASV limits\n",
				vclk->name, asv_table_ver);

		sprintf(buf, "OFFSET_%s", vclk->name);
		offset = ect_gen_param_get_table(gen_block, buf);
		if (offset && offset->num_of_col >= 2 + dvfs_domain->num_of_clock) {
			for (i = 0; i < offset->num_of_row; i++) {
				unsigned int *candidate =
					&offset->parameter[offset->num_of_col * i];

				if (candidate[0] == main_rev &&
				    candidate[1] == sub_rev) {
					offset_table = candidate;
					break;
				}
			}
		}

		if (offset && !offset_table)
			pr_warn("%s: no OFFSET row for revision %u.%u; using unshifted SFR addresses\n",
				vclk->name, main_rev, sub_rev);
	}

	vclk->num_rates = dvfs_domain->num_of_level;
	vclk->num_list = dvfs_domain->num_of_clock;
	vclk->max_freq = dvfs_domain->max_frequency;
	vclk->min_freq = dvfs_domain->min_frequency;

	if (minmax_table != NULL) {
		vclk->min_freq = minmax_table[MINMAX_MIN_FREQ] * 1000;
		vclk->max_freq = minmax_table[MINMAX_MAX_FREQ] * 1000;
	}
	pr_debug("ACPM_DVFS :%s\n", vclk->name);

	vclk->list = kzalloc(sizeof(unsigned int) * vclk->num_list, GFP_KERNEL);
	if (!vclk->list)
		return -EVCLKNOMEM;

	for (i = 0; i < dvfs_domain->num_of_clock; i++) {
		if (dvfs_domain->list_sfr[i] == ECT_DUMMY_SFR) {
			vclk->list[i] = INVALID_CLK_ID;
			continue;
		}
		if ((offset != NULL) && (offset_table != NULL))
			vclk->list[i] = cmucal_get_id_by_addr(dvfs_domain->list_sfr[i]
					+ (int)offset_table[2 + i]);
		else
			vclk->list[i] = cmucal_get_id_by_addr(dvfs_domain->list_sfr[i]);

		if (vclk->list[i] == INVALID_CLK_ID) {
			ret = -EVCLKINVAL;
			goto err_nomem1;
		}
	}

	vclk->lut = kzalloc(sizeof(struct vclk_lut) * vclk->num_rates,
			    GFP_KERNEL);
	if (!vclk->lut) {
		ret = -EVCLKNOMEM;
		goto err_nomem1;
	}

	for (i = 0; i < vclk->num_rates; i++) {
		vclk->lut[i].rate = dvfs_domain->list_level[i].level;
		params = kcalloc(vclk->num_list, sizeof(int), GFP_KERNEL);
		if (!params) {
			ret = -EVCLKNOMEM;
			if (i == 0)
				goto err_nomem2;
			for (i = i-1; i >= 0; i--)
				kfree(vclk->lut[i].params);
			goto err_nomem2;
		}

		for (j = 0; j < vclk->num_list; ++j) {
			idx = i * vclk->num_list + j;
			params[j] = dvfs_domain->list_dvfs_value[idx];
		}
		vclk->lut[i].params = params;
	}

	/*
	 * Keep the GEN MINMAX request inside the silicon ECT operating window.
	 * The ECT enable flags can further narrow the usable minimum/maximum.
	 */
	if (vclk->num_rates > 0) {
		unsigned int requested_min_freq = vclk->min_freq;
		unsigned int requested_max_freq = vclk->max_freq;
		unsigned int cal_min_freq = dvfs_domain->min_frequency;
		unsigned int cal_max_freq = dvfs_domain->max_frequency;
		unsigned int lowest_level_freq = 0;
		unsigned int highest_level_freq = 0;
		unsigned int lowest_enabled_freq = 0;
		unsigned int highest_enabled_freq = 0;
		bool has_enabled_levels = false;

		for (i = 0; i < vclk->num_rates; i++) {
			unsigned int level_freq = dvfs_domain->list_level[i].level;

			if (!lowest_level_freq || level_freq < lowest_level_freq)
				lowest_level_freq = level_freq;
			if (level_freq > highest_level_freq)
				highest_level_freq = level_freq;

			if (dvfs_domain->list_level[i].level_en) {
				has_enabled_levels = true;
				if (!lowest_enabled_freq ||
				    level_freq < lowest_enabled_freq)
					lowest_enabled_freq = level_freq;
				if (level_freq > highest_enabled_freq)
					highest_enabled_freq = level_freq;
			}
		}

		if (!has_enabled_levels) {
			lowest_enabled_freq = lowest_level_freq;
			highest_enabled_freq = highest_level_freq;
			pr_warn("%s: ECT has no enabled-level flags; retaining all OPP rows\n",
				vclk->name);
		}

		if (lowest_enabled_freq)
			cal_min_freq = max(cal_min_freq, lowest_enabled_freq);
		if (highest_enabled_freq)
			cal_max_freq = cal_max_freq ?
				min(cal_max_freq, highest_enabled_freq) :
				highest_enabled_freq;

		if (requested_min_freq < cal_min_freq)
			vclk->min_freq = cal_min_freq;
		if (cal_max_freq &&
		    (!requested_max_freq || requested_max_freq > cal_max_freq))
			vclk->max_freq = cal_max_freq;

		if (!vclk->min_freq || !vclk->max_freq ||
		    vclk->min_freq > vclk->max_freq) {
			pr_err("%s: invalid ECT/CAL operating range %u-%u kHz (requested %u-%u kHz)\n",
				vclk->name, vclk->min_freq, vclk->max_freq,
				requested_min_freq, requested_max_freq);
			ret = -EVCLKINVAL;
			goto err_nomem2;
		}

		pr_info("%s: requested range %u-%u kHz, ECT limits %u-%u kHz, enabled OPP bounds %u-%u kHz, effective range %u-%u kHz\n",
			vclk->name, requested_min_freq, requested_max_freq,
			dvfs_domain->min_frequency, dvfs_domain->max_frequency,
			lowest_enabled_freq, highest_enabled_freq,
			vclk->min_freq, vclk->max_freq);
	}

	vclk->boot_freq = 0;
	vclk->resume_freq = 0;

	if (minmax_table != NULL) {
		for (i = 0; i < vclk->num_rates; i++) {
			if (vclk_rate_is_enabled(vclk, vclk->lut[i].rate) &&
			    vclk->lut[i].rate == minmax_table[MINMAX_BOOT_FREQ] * 1000)
				vclk->boot_freq = vclk->lut[i].rate;
		}

		for (i = 0; i < vclk->num_rates; i++) {
			if (vclk_rate_is_enabled(vclk, vclk->lut[i].rate) &&
			    vclk->lut[i].rate == minmax_table[MINMAX_RESUME_FREQ] * 1000)
				vclk->resume_freq = vclk->lut[i].rate;
		}
	} else {
		if (dvfs_domain->boot_level_idx >= 0 &&
		    dvfs_domain->boot_level_idx < vclk->num_rates &&
		    vclk_rate_is_enabled(vclk,
			vclk->lut[dvfs_domain->boot_level_idx].rate))
			vclk->boot_freq =
				vclk->lut[dvfs_domain->boot_level_idx].rate;

		if (dvfs_domain->resume_level_idx >= 0 &&
		    dvfs_domain->resume_level_idx < vclk->num_rates &&
		    vclk_rate_is_enabled(vclk,
			vclk->lut[dvfs_domain->resume_level_idx].rate))
			vclk->resume_freq =
				vclk->lut[dvfs_domain->resume_level_idx].rate;
	}

	return ret;
err_nomem2:
	kfree(vclk->lut);
err_nomem1:
	kfree(vclk->list);

	return ret;
}

static struct ect_voltage_table *get_max_min_freq_lv(struct ect_voltage_domain *domain,
								 unsigned int version,
								 int *max_lv, int *min_lv)
{
	int i;
	int best_index = -1;
	unsigned int max_asv_version = 0;
	struct ect_voltage_table *table = NULL;

	if (!domain || !max_lv || !min_lv ||
	    !domain->table_list || !domain->num_of_table) {
		if (max_lv)
			*max_lv = -1;
		if (min_lv)
			*min_lv = -1;
		return NULL;
	}

	for (i = 0; i < domain->num_of_table; i++) {
		unsigned int table_version = domain->table_list[i].table_version;

		if (version == table_version) {
			best_index = i;
			break;
		}

		if (best_index < 0 || table_version > max_asv_version) {
			max_asv_version = table_version;
			best_index = i;
		}
	}

	if (best_index < 0) {
		*max_lv = -1;
		*min_lv = -1;
		return NULL;
	}

	table = &domain->table_list[best_index];
	if (table->table_version != version) {
		pr_warn("No ASV voltage table version %u; falling back to highest available version %u\n",
			version, table->table_version);
		asv_table_ver = table->table_version;
	}

	*max_lv = -1;
	*min_lv = -1;

	/*
	 * Older ECT voltage-table versions have no per-level enable bitmap.
	 * In that case, keep the DVFS ECT operating range and do not derive
	 * additional limits from an absent ASV mask.
	 */
	if (!table->level_en || domain->num_of_level <= 0)
		return table;

	/*
	 * ASV enables a contiguous range in the descending frequency table.
	 * Keep only the first contiguous enabled range; do not bridge disabled
	 * rows when calculating the usable minimum and maximum.
	 */
	for (i = 0; i < domain->num_of_level; i++) {
		if (table->level_en[i]) {
			if (*max_lv < 0)
				*max_lv = i;
			*min_lv = i;
		} else if (*max_lv >= 0) {
			break;
		}
	}

	return table;
}

static unsigned int vclk_get_lowest_enabled_rate(struct vclk *vclk,
							    bool *has_enable_flags)
{
	struct ect_dvfs_domain *dvfs_domain;
	void *dvfs_block;
	unsigned int lowest_rate = 0;
	bool has_enabled_level = false;
	int i;

	if (has_enable_flags)
		*has_enable_flags = false;

	if (!vclk)
		return 0;

	dvfs_block = ect_get_block("DVFS");
	if (!dvfs_block)
		return 0;

	dvfs_domain = ect_dvfs_get_domain(dvfs_block, vclk->name);
	if (!dvfs_domain || !dvfs_domain->list_level ||
	    dvfs_domain->num_of_level <= 0 ||
	    (unsigned int)dvfs_domain->num_of_level != vclk->num_rates)
		return 0;

	for (i = 0; i < dvfs_domain->num_of_level; i++) {
		unsigned int rate = dvfs_domain->list_level[i].level;

		if (!dvfs_domain->list_level[i].level_en)
			continue;

		has_enabled_level = true;
		if (!lowest_rate || rate < lowest_rate)
			lowest_rate = rate;
	}

	if (has_enable_flags)
		*has_enable_flags = has_enabled_level;

	/*
	 * Old DVFS ECT revisions can omit per-level flags. Return the lowest
	 * listed rate for diagnostics, but callers must not lower the floor
	 * unless the enable bitmap was actually present.
	 */
	if (!has_enabled_level) {
		for (i = 0; i < dvfs_domain->num_of_level; i++) {
			unsigned int rate = dvfs_domain->list_level[i].level;

			if (!lowest_rate || rate < lowest_rate)
				lowest_rate = rate;
		}
	}

	return lowest_rate;
}

static int vclk_get_asv_info(struct vclk *vclk)
{
	void *asv_block;
	struct ect_voltage_domain *domain;
	struct ect_voltage_table *table = NULL;
	int max_lv, min_lv;
	int ret = 0;
	unsigned int lowest_ect_freq;
	unsigned int previous_min_freq;
	bool has_ect_enable_flags = false;
	bool has_minmax_row = false;
	char buf[32];
	void *gen_block;
	struct ect_gen_param_table *minmax = NULL;

	asv_block = ect_get_block("ASV");
	if (asv_block == NULL)
		return -EVCLKNOENT;

	domain = ect_asv_get_domain(asv_block, vclk->name);
	if (domain == NULL)
		return -EVCLKINVAL;

	if (domain->num_of_level <= 0 || !domain->level_list ||
	    (unsigned int)domain->num_of_level != vclk->num_rates)
		return -EVCLKINVAL;

	gen_block = ect_get_block("GEN");
	if (gen_block) {
		sprintf(buf, "MINMAX_%s", vclk->name);
		minmax = ect_gen_param_get_table(gen_block, buf);
		if (minmax && minmax->num_of_col >= MINMAX_COL) {
			int i;

			for (i = 0; i < minmax->num_of_row; i++) {
				unsigned int *candidate =
					&minmax->parameter[minmax->num_of_col * i];

				if (candidate[0] == asv_table_ver) {
					has_minmax_row = true;
					break;
				}
			}
		}

		if (minmax && !has_minmax_row)
			pr_warn("%s: no matching MINMAX row for ASV version %u; applying ASV limits\n",
				vclk->name, asv_table_ver);
	}

	/* Apply ASV limits even when GEN MINMAX has a matching row. */
	table = get_max_min_freq_lv(domain, asv_table_ver, &max_lv, &min_lv);
	if (table == NULL)
		return -EVCLKFAULT;

	lowest_ect_freq = vclk_get_lowest_enabled_rate(vclk,
						       &has_ect_enable_flags);
	if (!table->level_en) {
		/*
		 * Legacy ASV data has no enable mask. Only lower the floor when
		 * DVFS ECT explicitly marks the lower OPPs as enabled; otherwise
		 * retain the conservative domain/GEN minimum.
		 */
		if (lowest_ect_freq && has_ect_enable_flags) {
			previous_min_freq = vclk->min_freq;
			vclk->min_freq = lowest_ect_freq;
			pr_info("%s: battery min floor ECT=%u kHz ASV-mask=legacy old=%u kHz new=%u kHz MINMAX=%s\n",
				vclk->name, lowest_ect_freq, previous_min_freq,
				vclk->min_freq,
				has_minmax_row ? "matched" : "not-matched");
		} else {
			pr_warn("%s: keep conservative min %u kHz; no ASV mask or explicit ECT enable flags\n",
				vclk->name, vclk->min_freq);
		}
		goto set_boot_resume;
	}

	if (max_lv >= 0) {
		unsigned int asv_max_freq = domain->level_list[max_lv] * 1000;

		/* Keep the stricter upper bound selected by DVFS/ASV. */
		vclk->max_freq = vclk->max_freq ?
			min(vclk->max_freq, asv_max_freq) : asv_max_freq;
	} else if (!vclk->max_freq) {
		vclk->max_freq = -1;
	}

	if (min_lv >= 0) {
		unsigned int asv_min_freq = domain->level_list[min_lv] * 1000;

		if (lowest_ect_freq && has_ect_enable_flags) {
			previous_min_freq = vclk->min_freq;
			/*
			 * The usable lower bound is the intersection of ECT-enabled
			 * and ASV-enabled OPPs. Ignore stale scalar floors only when
			 * both independent enable/range tables provide valid data.
			 */
			vclk->min_freq = max(lowest_ect_freq, asv_min_freq);
			pr_info("%s: battery min floor ECT=%u kHz ASV=%u kHz old=%u kHz new=%u kHz MINMAX=%s\n",
				vclk->name, lowest_ect_freq, asv_min_freq,
				previous_min_freq, vclk->min_freq,
				has_minmax_row ? "matched" : "not-matched");
		} else {
			vclk->min_freq = max(vclk->min_freq, asv_min_freq);
			pr_warn("%s: keeping conservative min %u kHz; no explicit ECT enable flags\n",
				vclk->name, vclk->min_freq);
		}
	} else if (!vclk->min_freq) {
		vclk->min_freq = -1;
	}

set_boot_resume:
	/*
	 * ASV tables from older ECT versions use -1 for these indices.
	 * Preserve boot/resume frequencies already selected from DVFS ECT.
	 */
	if (table->boot_level_idx >= 0 &&
	    table->boot_level_idx < domain->num_of_level)
		vclk->boot_freq =
			domain->level_list[table->boot_level_idx] * 1000;

	if (table->resume_level_idx >= 0 &&
	    table->resume_level_idx < domain->num_of_level)
		vclk->resume_freq =
			domain->level_list[table->resume_level_idx] * 1000;

	if (!vclk->min_freq || !vclk->max_freq ||
	    vclk->min_freq > vclk->max_freq) {
		pr_err("%s: invalid ECT/ASV range %u-%u kHz after min-floor selection\n",
			vclk->name, vclk->min_freq, vclk->max_freq);
		return -EVCLKINVAL;
	}

	pr_debug("   num_rates    : %7d\n", vclk->num_rates);
	pr_debug("   num_clk_list : %7d\n", vclk->num_list);
	pr_debug("   max_freq     : %7d\n", vclk->max_freq);
	pr_debug("   min_freq     : %7d\n", vclk->min_freq);
	pr_debug("   boot_freq    : %7d\n", vclk->boot_freq);
	pr_debug("   resume_freq  : %7d\n", vclk->resume_freq);
	pr_info("%s: final validated DVFS range %u-%u kHz\n",
		vclk->name, vclk->min_freq, vclk->max_freq);

	return ret;
}

static void vclk_bind(void)
{
	struct vclk *vclk;
	int i;
	bool warn_on = 0;
	int ret;

	for (i = 0; i < cmucal_get_list_size(ACPM_VCLK_TYPE); i++) {
		vclk = cmucal_get_node(ACPM_VCLK_TYPE | i);
		if (!vclk) {
			pr_err("cannot found vclk node %x\n", i);
			continue;
		}

		ret = vclk_get_dfs_info(vclk);
		if (ret == -EVCLKNOENT) {
			if (!warn_on)
				pr_warn("ECT DVFS not found\n");
			warn_on = 1;
		} else if (ret) {
			pr_err("ECT DVFS [%s] not found %d\n",
				   vclk->name, ret);
		} else {
			ret = vclk_get_asv_info(vclk);
			if (ret)
				pr_err("ECT ASV [%s] not found %d\n",
					vclk->name, ret);
		}
	}
}

int vclk_register_ops(unsigned int id, struct vclk_trans_ops *ops)
{
	struct vclk *vclk;

	if (IS_DFS_VCLK(id)) {
		vclk = cmucal_get_node(id);
		if (!vclk)
			return -EVCLKINVAL;
		vclk->ops = ops;

		return 0;
	}

	return -EVCLKNOENT;
}

int __init vclk_initialize(void)
{
	pr_info("vclk initialize for cmucal\n");

	ra_init();

	asv_table_ver = asv_table_init();
	id_get_rev(&main_rev, &sub_rev);

	vclk_bind();

	return 0;
}
