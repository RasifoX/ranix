/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the core names and no card in a PC of one GPU needs: servers' links and
 * switches, Tegra chips, confidential computing, memory cgroups for a card's memory,
 * handing buffers to other drivers. The core's own answers for "not here" are a
 * status or zero; nvidia.debug=0 on the command line tells the first call of each. */
#include "glue.h"
#include <kernel/lib/string.h>

int firmware_booted_efi(void);

static void once(uint8_t *said, const char *name)
{
	if (*said) return;
	*said = 1;
	nv_printf(NV_DBG_INFO, "nvidia: %s: not in Ranix\n", name);
}
/* The symbol alone counts: the arguments and the type are the caller's. */
#define ABSENT(name, value) \
	long absent_##name(void) __asm__(#name); \
	long absent_##name(void) { static uint8_t said; once(&said, #name); return (value); }
#define UNSUPPORTED(name) ABSENT(name, NV_ERR_NOT_SUPPORTED)
#define ZERO(name)        ABSENT(name, 0)

/* a status */
#define STATUSES(X) \
	X(nv_acpi_d3cold_dsm_for_upstream_port) X(nv_acpi_ddc_method) X(nv_acpi_dod_method) X(nv_acpi_dsm_method) \
	X(nv_acpi_get_powersource) X(nv_acpi_mux_method) X(nv_acpi_rom_method) X(nv_acquire_fabric_mgmt_cap) \
	X(nv_alias_pages) X(nv_bpmp_send_mrq) X(nv_dma_import_dma_buf) X(nv_dma_import_from_fd) X(nv_dma_import_sgt) \
	X(nv_dma_init_sysmem_window_for_fabric_access) X(nv_dma_map_peer) X(nv_emit_tracepoint_gpu_op_event) \
	X(nv_enable_clk) X(nv_get_carveout_info) X(nv_get_current_irq_priv_data) X(nv_get_device_memory_config) \
	X(nv_get_egm_info) X(nv_get_max_freq) X(nv_get_num_dpaux_instances) X(nv_get_phys_pages) \
	X(nv_get_syncpoint_aperture) X(nv_get_tegra_brightness_level) X(nv_i2c_bus_status) X(nv_i2c_transfer) \
	X(nv_imp_enable_disable_rfl) X(nv_imp_get_import_data) X(nv_imp_get_uefi_data) X(nv_imp_icc_set_bw) \
	X(nv_indicate_idle) X(nv_indicate_not_idle) X(nv_pci_read_gpu_pdi_from_dvsec) X(nv_register_sgt) \
	X(nv_revoke_gpu_mappings) X(nv_schedule_uvm_drain_p2p) X(nv_set_freq) X(nv_set_tegra_brightness_level) \
	X(nv_tegra_dce_client_ipc_send_recv) X(nv_tegra_dce_register_ipc_client) X(nv_tegra_dce_unregister_ipc_client) \
	X(os_alloc_pages_node) X(os_allocate_temporary_file) X(os_call_vgpu_vfio) X(os_device_vm_present) \
	X(os_dmem_cgroup_try_charge) X(os_enable_pci_req_atomics) X(os_get_acpi_rsdp_from_uefi) \
	X(os_get_numa_node_memory_usage) X(os_get_smbios_header) X(os_get_tegra_platform) X(os_inject_vgx_msi) \
	X(os_iommu_sva_bind) X(os_numa_add_gpu_memory) X(os_numa_memblock_size) X(os_numa_remove_gpu_memory) \
	X(os_offline_page_at_address) X(os_read_device_cert_digests) X(os_read_device_certificate) X(os_read_file) \
	X(os_tegra_igpu_perf_boost) X(os_write_file)
STATUSES(UNSUPPORTED)

/* nothing, no, none, NULL */
#define NONES(X) \
	X(nv_acpi_is_battery_present) X(nv_acpi_methods_uninit) X(nv_allow_runtime_suspend) X(nv_audio_dynamic_power) \
	X(nv_control_soc_irqs) X(nv_disable_clk) X(nv_disallow_runtime_suspend) \
	X(nv_dma_destroy_sysmem_window_for_fabric_access) X(nv_dma_get_dev_pagemap) X(nv_dma_is_map_resource_usable) \
	X(nv_dma_put_dev_pagemap) X(nv_dma_release_dma_buf) X(nv_dma_release_sgt) X(nv_dma_unmap_peer) \
	X(nv_dynamic_power_available) X(nv_flush_coherent_cpu_cache_range) X(nv_get_current_irq_type) \
	X(nv_grdma_pci_topology_supported) X(nv_i2c_add_adapter) X(nv_i2c_del_adapter) X(nv_i2c_unregister_clients) \
	X(nv_idle_holdoff) X(nv_is_chassis_notebook) X(nv_pci_cxl_set_caching) X(nv_pci_tegra_pm_deinit) \
	X(nv_pci_tegra_pm_init) X(nv_platform_supports_s0ix) X(nv_s2idle_pm_configured) X(nv_schedule_uvm_isr) \
	X(nv_schedule_uvm_resume_p2p) X(nv_tegra_get_rm_interface_type) X(nv_unregister_sgt) X(nv_uvm_resume) \
	X(nv_uvm_suspend) X(os_add_record_for_crashLog) X(os_cgroup_for_pid) X(os_cgroup_get) X(os_cgroup_get_from_fd) \
	X(os_cgroup_implementation) X(os_cgroup_parent) X(os_cgroup_put) X(os_close_file) \
	X(os_delete_record_for_crashLog) X(os_disable_console_access) X(os_dmem_cgroup_pool_state_put) \
	X(os_dmem_cgroup_register_region) X(os_dmem_cgroup_state_evict_valuable) X(os_dmem_cgroup_uncharge) \
	X(os_dmem_cgroup_unregister_region) X(os_enable_console_access) X(os_get_grid_csp_support) \
	X(os_get_reclaimable_memory_usage) X(os_imex_channel_count) X(os_iommu_sva_unbind) \
	X(os_is_bif_reset_supported) X(os_is_grid_supported) X(os_is_nvswitch_present) X(os_is_tdisp_tdi_run_state) \
	X(os_is_vgx_hyper) X(os_map_device_paddr_range_protected) X(os_nv_cap_close_fd) X(os_nv_cap_create_dir_entry) \
	X(os_nv_cap_create_file_entry) X(os_nv_cap_destroy_entry) X(os_pci_remove) X(os_pci_remove_supported) \
	X(os_supports_kernel_suspend_notifiers)
NONES(ZERO)

/* NVLink and NVSwitch: their libraries are not started */
#define LINKS(X) \
	X(nvlink_acquireLock) X(nvlink_acquire_fabric_mgmt_cap) X(nvlink_allocLock) X(nvlink_assert) X(nvlink_free) \
	X(nvlink_freeLock) X(nvlink_get_platform_time) X(nvlink_is_admin) X(nvlink_is_fabric_manager) X(nvlink_malloc) \
	X(nvlink_memcpy) X(nvlink_memset) X(nvlink_releaseLock) X(nvlink_sleep) X(nvlink_strcmp) X(nvlink_strcpy) \
	X(nvlink_strlen) X(nvswitch_os_acquire_fabric_mgmt_cap) X(nvswitch_os_add_client_event) \
	X(nvswitch_os_alloc_contig_memory) X(nvswitch_os_assert_log) X(nvswitch_os_free) \
	X(nvswitch_os_free_contig_memory) X(nvswitch_os_get_os_version) X(nvswitch_os_get_pid) \
	X(nvswitch_os_get_platform_time) X(nvswitch_os_get_platform_time_epoch) \
	X(nvswitch_os_get_supported_register_events_params) X(nvswitch_os_is_admin) X(nvswitch_os_is_fabric_manager) \
	X(nvswitch_os_is_uuid_in_blacklist) X(nvswitch_os_malloc_trace) X(nvswitch_os_map_dma_region) \
	X(nvswitch_os_mem_read32) X(nvswitch_os_mem_write32) X(nvswitch_os_memcpy) X(nvswitch_os_memset) \
	X(nvswitch_os_notify_client_event) X(nvswitch_os_override_platform) X(nvswitch_os_print) \
	X(nvswitch_os_read_registry_dword) X(nvswitch_os_remove_client_event) X(nvswitch_os_report_error) \
	X(nvswitch_os_set_dma_mask) X(nvswitch_os_sleep) X(nvswitch_os_snprintf) X(nvswitch_os_strlen) \
	X(nvswitch_os_strncmp) X(nvswitch_os_sync_dma_region_for_cpu) X(nvswitch_os_sync_dma_region_for_device) \
	X(nvswitch_os_unmap_dma_region) X(nvswitch_os_vsnprintf)
LINKS(ZERO)

/* the cryptography of confidential computing: every call fails */
#define CRYPTO(X) \
	X(libspdm_aead_aes_gcm_decrypt) X(libspdm_aead_aes_gcm_decrypt_prealloc) X(libspdm_aead_aes_gcm_encrypt) \
	X(libspdm_aead_aes_gcm_encrypt_prealloc) X(libspdm_aead_free) X(libspdm_aead_gcm_prealloc) \
	X(libspdm_asn1_get_tag) X(libspdm_check_crypto_backend) X(libspdm_decode_base64) X(libspdm_ec_compute_key) \
	X(libspdm_ec_free) X(libspdm_ec_generate_key) X(libspdm_ec_get_public_key_from_x509) X(libspdm_ec_new_by_nid) \
	X(libspdm_ecdsa_sign) X(libspdm_ecdsa_verify) X(libspdm_encode_base64) X(libspdm_hkdf_sha256_expand) \
	X(libspdm_hkdf_sha256_extract) X(libspdm_hkdf_sha384_expand) X(libspdm_hkdf_sha384_extract) \
	X(libspdm_hmac_sha256_all) X(libspdm_hmac_sha256_duplicate) X(libspdm_hmac_sha256_final) \
	X(libspdm_hmac_sha256_free) X(libspdm_hmac_sha256_new) X(libspdm_hmac_sha256_set_key) \
	X(libspdm_hmac_sha256_update) X(libspdm_hmac_sha384_all) X(libspdm_hmac_sha384_duplicate) \
	X(libspdm_hmac_sha384_final) X(libspdm_hmac_sha384_free) X(libspdm_hmac_sha384_new) \
	X(libspdm_hmac_sha384_set_key) X(libspdm_hmac_sha384_update) X(libspdm_random_bytes) X(libspdm_rsa_free) \
	X(libspdm_rsa_get_public_key_from_x509) X(libspdm_rsa_new) X(libspdm_rsa_pss_sign) X(libspdm_rsa_pss_verify) \
	X(libspdm_rsa_set_key) X(libspdm_sha256_duplicate) X(libspdm_sha256_final) X(libspdm_sha256_free) \
	X(libspdm_sha256_hash_all) X(libspdm_sha256_init) X(libspdm_sha256_new) X(libspdm_sha256_update) \
	X(libspdm_sha384_duplicate) X(libspdm_sha384_final) X(libspdm_sha384_free) X(libspdm_sha384_hash_all) \
	X(libspdm_sha384_init) X(libspdm_sha384_new) X(libspdm_sha384_update) X(libspdm_x509_compare_date_time) \
	X(libspdm_x509_get_cert_from_cert_chain) X(libspdm_x509_get_extended_basic_constraints) \
	X(libspdm_x509_get_extended_key_usage) X(libspdm_x509_get_extension_data) X(libspdm_x509_get_issuer_name) \
	X(libspdm_x509_get_key_usage) X(libspdm_x509_get_serial_number) X(libspdm_x509_get_signature_algorithm) \
	X(libspdm_x509_get_subject_name) X(libspdm_x509_get_validity) X(libspdm_x509_get_version) \
	X(libspdm_x509_set_date_time) X(libspdm_x509_verify_cert) X(libspdm_x509_verify_cert_chain)
CRYPTO(ZERO)

nv_cap_t *nvidia_caps_root;    /* /proc/driver/nvidia/capabilities: MIG's, none */

/* these answer through a pointer or mean failure by another number */
int os_nv_cap_validate_and_dup_fd(const nv_cap_t *cap, int fd) { (void)cap; (void)fd; return -1; }
NvS32 os_imex_channel_get(NvU64 d) { (void)d; return -1; }
NvBool os_is_efi_enabled(void) { return firmware_booted_efi() ? NV_TRUE : NV_FALSE; }
void nv_acpi_methods_init(NvU32 *present) { *present = 0; }
void nv_get_updated_emu_seg(NvU32 *start, NvU32 *end) { (void)start; (void)end; }
void nv_get_disp_smmu_stream_ids(nv_state_t *nv, NvU32 *iso, NvU32 *niso) { (void)nv; *iso = *niso = 0; }
/* the console's picture, when it is in this card's memory: the core keeps that */
void nv_get_screen_info(nv_state_t *nv, NvU64 *base, NvU32 *w, NvU32 *h, NvU32 *depth, NvU32 *pitch, NvU64 *size)
{
	(void)nv;
	*base = *size = 0;
	*w = *h = *depth = *pitch = 0;
}
