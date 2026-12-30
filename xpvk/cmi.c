// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_KHR_copy_memory_indirect on the A660. The 863.1 driver's entry point records nothing there (measured
// 2026-12-24), so copies are compute work (cmi.comp): one group adds up what the commands of a batch need, one indirect
// dispatch then does them all, every group looking up its command. (A dispatch per command took 1.8 us each on the GPU.)
// The app's compute pipeline and push constants are put back afterwards. Copies to images are reported unsupported.
#include "xpvk.h"
#include <stdlib.h>
#include <string.h>

static const uint32_t g_spv[] = {
#include "cmi_spv.inc"
};
enum { BATCH = 4096, NPUSH = 8 };
typedef struct { uint32_t cmd[2], arg[2], stride, n, copying; } params;
struct xp_cmi { VkPipelineLayout layout; VkPipeline pipe; PFN_vkCmdBindPipeline bind; PFN_vkCmdPushConstants push; PFN_vkCmdPushConstants2 push2; };
/* the compute state a copy disturbs, per command buffer; push: the calls that filled data, oldest first */
typedef struct { VkPipeline pipe; int n; struct { VkPipelineLayout l; VkShaderStageFlags st; uint32_t off, size; } push[NPUSH]; uint8_t data[XP_MAX_PUSH]; } state;

int xp_cmi_device_init(xp_device *d)
{
	struct xp_cmi *x = calloc(1, sizeof(*x));
	if (!x || !xp_a6xx_ok) { free(x); return -1; }
	d->cmi = x;
	VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(g_spv), g_spv }; VkShaderModule m = VK_NULL_HANDLE;
	VkPushConstantRange r = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params) };
	VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &r };
	int ok = !d->CreateShaderModule(d->dev, &mi, NULL, &m) && !d->CreatePipelineLayout(d->dev, &li, NULL, &x->layout);
	VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main" }, x->layout };
	ok = ok && !d->CreateComputePipelines(d->dev, VK_NULL_HANDLE, 1, &pi, NULL, &x->pipe);
	if (m) d->DestroyShaderModule(d->dev, m, NULL);
	if (!ok) { xp_cmi_device_destroy(d); return -1; }
	x->bind = d->CmdBindPipeline; x->push = d->CmdPushConstants;
	return 0;
}

void xp_cmi_device_destroy(xp_device *d)
{
	if (!d->cmi) return;
	if (d->cmi->pipe) d->DestroyPipeline(d->dev, d->cmi->pipe, NULL);
	if (d->cmi->layout) d->DestroyPipelineLayout(d->dev, d->cmi->layout, NULL);
	free(d->cmi); d->cmi = NULL;
}

static state *of(VkCommandBuffer c)
{
	void **p = xp_cb_cmi(c);
	if (p && !*p) *p = calloc(1, sizeof(state));
	return p ? *p : NULL;
}

static VKAPI_ATTR void VKAPI_CALL xp_m_CmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p)
{
	state *s = bp == VK_PIPELINE_BIND_POINT_COMPUTE ? of(c) : NULL;
	if (s) s->pipe = p;
	xp_dev_of_cmd(c)->cmi->bind(c, bp, p);
}

static void note_push(VkCommandBuffer c, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t size, const void *data)
{
	state *s = st & VK_SHADER_STAGE_COMPUTE_BIT && off + size <= XP_MAX_PUSH ? of(c) : NULL;
	if (!s) return;
	memcpy(s->data + off, data, size);
	for (int i = 0; i < s->n; i++) if (s->push[i].off == off && s->push[i].size == size) { s->push[i].l = l; s->push[i].st = st; return; }
	if (s->n == NPUSH) {	/* this layout covers what the oldest call did if it covers anything of it that is still used */
		uint32_t a = s->push[0].off, e = a + s->push[0].size;
		memmove(s->push, s->push + 1, (NPUSH - 1) * sizeof(s->push[0])); s->n--;
		if (a < s->push[0].off) { s->push[0].size += s->push[0].off - a; s->push[0].off = a; }
		if (e > s->push[0].off + s->push[0].size) s->push[0].size = e - s->push[0].off;
	}
	s->push[s->n].l = l; s->push[s->n].st = st; s->push[s->n].off = off; s->push[s->n++].size = size;
}
static VKAPI_ATTR void VKAPI_CALL xp_m_CmdPushConstants(VkCommandBuffer c, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t size, const void *data)
{
	note_push(c, l, st, off, size, data);
	xp_dev_of_cmd(c)->cmi->push(c, l, st, off, size, data);
}
static VKAPI_ATTR void VKAPI_CALL xp_m_CmdPushConstants2(VkCommandBuffer c, const VkPushConstantsInfo *i)
{
	note_push(c, i->layout, i->stageFlags, i->offset, i->size, i->pValues);
	xp_dev_of_cmd(c)->cmi->push2(c, i);
}

void xp_compute_restore(VkCommandBuffer c)
{
	struct xp_cmi *x = xp_dev_of_cmd(c)->cmi; state *s = x ? of(c) : NULL;
	if (s && s->pipe) x->bind(c, VK_PIPELINE_BIND_POINT_COMPUTE, s->pipe);
	for (int j = 0; s && j < s->n; j++) x->push(c, s->push[j].l, s->push[j].st, s->push[j].off, s->push[j].size, s->data + s->push[j].off);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdCopyMemoryIndirectKHR(VkCommandBuffer c, const VkCopyMemoryIndirectInfoKHR *i)
{
	xp_device *d = xp_dev_of_cmd(c); struct xp_cmi *x = d->cmi;
	if (!x || !i->copyCount) return;
	VkMemoryBarrier b0 = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT };
	VkMemoryBarrier b1 = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT };
	VkMemoryBarrier b2 = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
	xp_cond_pause(c, 1);	/* a condition does not apply to copies */
	d->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b0, 0, NULL, 0, NULL);
	d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, x->pipe);
	for (uint32_t k = 0; k < i->copyCount; k += BATCH) {
		uint32_t n = i->copyCount - k < BATCH ? i->copyCount - k : BATCH, off; VkBuffer buf;
		if (xp_cb_scratch(c, (4 + n) * 4, &buf, &off)) break;
		uint64_t cmd = i->copyAddressRange.address + k * i->copyAddressRange.stride, arg = xp_buffer_address(buf, off);
		params p = { { (uint32_t)cmd, (uint32_t)(cmd >> 32) }, { (uint32_t)arg, (uint32_t)(arg >> 32) }, (uint32_t)i->copyAddressRange.stride, n, 0 };
		d->CmdPushConstants(c, x->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
		d->CmdDispatch(c, 1, 1, 1);
		d->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b1, 0, NULL, 0, NULL);
		p.copying = 1;
		d->CmdPushConstants(c, x->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
		d->CmdDispatchIndirect(c, buf, off);
	}
	d->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b2, 0, NULL, 0, NULL);
	xp_compute_restore(c);
	xp_cond_pause(c, 0);
}

/* next: what the device would use for name without this file */
PFN_vkVoidFunction xp_cmi_proc(xp_device *d, const char *name, PFN_vkVoidFunction next)
{
	struct xp_cmi *x = d->cmi;
	if (!strcmp(name, "vkCmdCopyMemoryIndirectKHR")) return (PFN_vkVoidFunction)xp_CmdCopyMemoryIndirectKHR;
	if (!strcmp(name, "vkCmdBindPipeline")) { x->bind = (PFN_vkCmdBindPipeline)next; return (PFN_vkVoidFunction)xp_m_CmdBindPipeline; }
	if (!strcmp(name, "vkCmdPushConstants")) { x->push = (PFN_vkCmdPushConstants)next; return (PFN_vkVoidFunction)xp_m_CmdPushConstants; }
	if (!strncmp(name, "vkCmdPushConstants2", 19)) { x->push2 = (PFN_vkCmdPushConstants2)next; return (PFN_vkVoidFunction)xp_m_CmdPushConstants2; }
	return NULL;
}
PFN_vkVoidFunction xp_cmi_instance_proc(const char *name)
{
	return xp_a6xx_ok && !strcmp(name, "vkCmdCopyMemoryIndirectKHR") ? (PFN_vkVoidFunction)xp_CmdCopyMemoryIndirectKHR : NULL;
}
