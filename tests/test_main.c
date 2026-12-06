/*
 * MarvellAirPort - test entry point.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include <stdio.h>

int mv_test_failures;
int mv_test_checks;
const char *mv_test_current = "";

int mv_test_run(void (*fn)(void), const char *name)
{
    int before = mv_test_failures;

    mv_test_current = name;
    fn();
    if (mv_test_failures == before)
        printf("ok   %s\n", name);
    else
        printf("FAIL %s\n", name);
    return mv_test_failures == before ? 0 : 1;
}

int mv_test_summary(void)
{
    printf("\n%d checks, %d failures\n", mv_test_checks, mv_test_failures);
    return mv_test_failures ? 1 : 0;
}

TEST_DECL(dev_send_ok);
TEST_DECL(dev_sequence_numbers);
TEST_DECL(dev_fw_error);
TEST_DECL(dev_bad_response);
TEST_DECL(dev_timeout);
TEST_DECL(dev_oversize);
TEST_DECL(dev_late_interrupt);
TEST_DECL(crypto_aes);
TEST_DECL(crypto_sha1);
TEST_DECL(crypto_hmac_prf);
TEST_DECL(crypto_const_time);
TEST_DECL(le_accessors);
TEST_DECL(hw_pfu_desc);
TEST_DECL(hw_evt_desc);
TEST_DECL(hw_tx_ptr);
TEST_DECL(hw_rx_ptr);
TEST_DECL(hw_evt_ptr);
TEST_DECL(hw_ring_counts);
TEST_DECL(fw_iter_blocks);
TEST_DECL(fw_iter_rejects_bad);
TEST_DECL(fw_wifi_only);
TEST_DECL(fw_combo_cmd6);
TEST_DECL(fw_combo_cmd7_then_cmd1);
TEST_DECL(fw_rejects_invalid);
TEST_DECL(fw_segmented_image);
TEST_DECL(fw_transfer_count);
TEST_DECL(fw_real_image);
TEST_DECL(log_formatting);
TEST_DECL(log_level_filter);
TEST_DECL(log_truncation);
TEST_DECL(log_without_sink);
TEST_DECL(status_names);
TEST_DECL(mlan_intf_hdr);
TEST_DECL(mlan_cmd_hdr);
TEST_DECL(mlan_seq_pack);
TEST_DECL(mlan_response_check);
TEST_DECL(scan_two_bss);
TEST_DECL(scan_over_capacity);
TEST_DECL(scan_truncated_response);
TEST_DECL(scan_chan_band_tlv);
TEST_DECL(scan_hidden_ssid_and_ibss);
TEST_DECL(scan_ie_iter);
TEST_DECL(scan_ie_malformed);
TEST_DECL(scan_rsn_basic);
TEST_DECL(scan_rsn_truncated_and_unknown);
TEST_DECL(scan_chan_freq);
TEST_DECL(scan_rssi_metric);

/* command builders */
TEST_DECL(cmd_func_init);
TEST_DECL(cmd_func_shutdown);
TEST_DECL(cmd_get_hw_spec);
TEST_DECL(cmd_mac_control);
TEST_DECL(cmd_scan_directed);
TEST_DECL(cmd_scan_wildcard);
TEST_DECL(cmd_scan_invalid);
TEST_DECL(cmd_scan_multi);
TEST_DECL(cmd_scan_multi_invalid);
TEST_DECL(cmd_rssi_info);
TEST_DECL(cmd_rsp_rssi_info);
TEST_DECL(cmd_rsp_rssi_info_bad);
TEST_DECL(cmd_mac_address);
TEST_DECL(cmd_mac_multicast);
TEST_DECL(cmd_key_ptk);
TEST_DECL(cmd_key_gtk);
TEST_DECL(cmd_key_invalid);
TEST_DECL(cmd_enospc);
TEST_DECL(cmd_rsp_hw_spec);
TEST_DECL(cmd_rsp_hw_spec_bad);
TEST_DECL(cmd_rsp_mac_control);
TEST_DECL(scan_truncation_loop);
TEST_DECL(bringup_sequence);
TEST_DECL(bringup_ps_enabled);
TEST_DECL(bringup_skips_tx_buff);
TEST_DECL(bringup_aborts_at_failure);
TEST_DECL(bringup_rejects_bad_args);
TEST_DECL(bringup_amsdu_builder);
TEST_DECL(data_ring_init);
TEST_DECL(data_tx_single_frame);
TEST_DECL(data_tx_full_ring);
TEST_DECL(data_tx_without_pci_read_op);
TEST_DECL(data_tx_oversize);
TEST_DECL(data_tx_complete_zero);
TEST_DECL(data_tx_complete_one);
TEST_DECL(data_tx_complete_wrap);
TEST_DECL(data_rx_single_frame);
TEST_DECL(data_rx_empty);
TEST_DECL(data_rx_wrap);
TEST_DECL(data_rx_bad_descriptor_length);
TEST_DECL(data_rx_bad_type);
TEST_DECL(data_rx_short_header);
TEST_DECL(data_rx_header_only);
TEST_DECL(data_rx_longer_than_descriptor);
TEST_DECL(crypto_aes_decrypt);
TEST_DECL(crypto_aes_unwrap);
TEST_DECL(crypto_pbkdf2);
TEST_DECL(wpa_pmk_passphrase);
TEST_DECL(wpa_derive_ptk);
TEST_DECL(wpa_handshake);
TEST_DECL(wpa_retransmit_m1);
TEST_DECL(wpa_mic_failure);
TEST_DECL(wpa_replay);
TEST_DECL(wpa_bad_frames);
TEST_DECL(wpa_plaintext_gtk);
TEST_DECL(wpa_kde_alt_types);
TEST_DECL(wpa_send_failure);
TEST_DECL(wpa_reset);
TEST_DECL(wpa_init_validation);
TEST_DECL(fwdl_single_block);
TEST_DECL(fwdl_many_blocks);
TEST_DECL(fwdl_crc_retry);
TEST_DECL(fwdl_crc_exhausted);
TEST_DECL(fwdl_doorbell_timeout);
TEST_DECL(fwdl_bad_image);
TEST_DECL(fwdl_wait_ready);

/* association */
TEST_DECL(assoc_bytes);
TEST_DECL(assoc_without_rsn);
TEST_DECL(assoc_capinfo_masked);
TEST_DECL(assoc_invalid);
TEST_DECL(assoc_enospc);
TEST_DECL(deauth_bytes);
TEST_DECL(assoc_rsp_ok);
TEST_DECL(assoc_rsp_failure_status);
TEST_DECL(assoc_rsp_malformed);

/* event ring */
TEST_DECL(evt_init);
TEST_DECL(evt_empty_acks_event_done);
TEST_DECL(evt_single_event);
TEST_DECL(evt_busy_until_released);
TEST_DECL(evt_release_without_inflight);
TEST_DECL(evt_wrap_around);
TEST_DECL(evt_full_ring);
TEST_DECL(evt_bad_type_recycled);
TEST_DECL(evt_bad_descriptor_length);
TEST_DECL(evt_truncated_header);
TEST_DECL(evt_frame_longer_than_descriptor);

/* station state machine */
TEST_DECL(station_names);
TEST_DECL(station_invalid_init);
TEST_DECL(station_invalid_connect);
TEST_DECL(station_happy_path);
TEST_DECL(station_out_of_order_eapol);
TEST_DECL(station_no_ap);
TEST_DECL(station_bssid_pinned_mismatch);
TEST_DECL(station_select_strongest_rssi);
TEST_DECL(station_bssid_override);
TEST_DECL(station_hidden_ssid);
TEST_DECL(station_refuse_open);
TEST_DECL(station_refuse_wpa1);
TEST_DECL(station_refuse_wpa3);
TEST_DECL(station_refuse_tkip);
TEST_DECL(station_refuse_enterprise);
TEST_DECL(station_refuse_psk_sha256);
TEST_DECL(station_refuse_mfp_required);
TEST_DECL(station_refuse_group_tkip);
TEST_DECL(station_skips_unusable_ap);
TEST_DECL(station_assoc_rejected_retry);
TEST_DECL(station_backoff_exhaustion);
TEST_DECL(station_scan_op_failure);
TEST_DECL(station_assoc_op_failure);
TEST_DECL(station_assoc_late_event);
TEST_DECL(station_handshake_timeout);
TEST_DECL(station_mic_failure);
TEST_DECL(station_send_eapol_failure);
TEST_DECL(station_install_ptk_failure);
TEST_DECL(station_install_gtk_failure);
TEST_DECL(station_gtk_absent);
TEST_DECL(station_link_up_failure);
TEST_DECL(station_link_lost_reconnect);
TEST_DECL(station_link_lost_during_handshake);
TEST_DECL(station_disconnect_states);
TEST_DECL(station_reset_from_connected);
TEST_DECL(station_restart_while_connected);

int main(void)
{
    printf("MarvellAirPort host tests\n");
    RUN(le_accessors);
    RUN(hw_pfu_desc);
    RUN(hw_evt_desc);
    RUN(hw_tx_ptr);
    RUN(hw_rx_ptr);
    RUN(hw_evt_ptr);
    RUN(hw_ring_counts);
    RUN(fw_iter_blocks);
    RUN(fw_iter_rejects_bad);
    RUN(fw_wifi_only);
    RUN(fw_combo_cmd6);
    RUN(fw_combo_cmd7_then_cmd1);
    RUN(fw_rejects_invalid);
    RUN(fw_segmented_image);
    RUN(fw_transfer_count);
    RUN(fw_real_image);
    RUN(log_formatting);
    RUN(log_level_filter);
    RUN(log_truncation);
    RUN(log_without_sink);
    RUN(status_names);
    RUN(mlan_intf_hdr);
    RUN(mlan_cmd_hdr);
    RUN(mlan_seq_pack);
    RUN(mlan_response_check);
    RUN(scan_two_bss);
    RUN(scan_over_capacity);
    RUN(scan_truncated_response);
    RUN(scan_chan_band_tlv);
    RUN(scan_hidden_ssid_and_ibss);
    RUN(scan_ie_iter);
    RUN(scan_ie_malformed);
    RUN(scan_rsn_basic);
    RUN(scan_rsn_truncated_and_unknown);
    RUN(scan_chan_freq);
    RUN(scan_rssi_metric);

    /* command builders */
    RUN(cmd_func_init);
    RUN(cmd_func_shutdown);
    RUN(cmd_get_hw_spec);
    RUN(cmd_mac_control);
    RUN(cmd_scan_directed);
    RUN(cmd_scan_wildcard);
    RUN(cmd_scan_invalid);
    RUN(cmd_scan_multi);
    RUN(cmd_scan_multi_invalid);
    RUN(cmd_rssi_info);
    RUN(cmd_rsp_rssi_info);
    RUN(cmd_rsp_rssi_info_bad);
    RUN(cmd_mac_address);
    RUN(cmd_mac_multicast);
    RUN(cmd_key_ptk);
    RUN(cmd_key_gtk);
    RUN(cmd_key_invalid);
    RUN(cmd_enospc);
    RUN(cmd_rsp_hw_spec);
    RUN(cmd_rsp_hw_spec_bad);
    RUN(cmd_rsp_mac_control);
    RUN(scan_truncation_loop);
    RUN(bringup_sequence);
    RUN(bringup_ps_enabled);
    RUN(bringup_skips_tx_buff);
    RUN(bringup_aborts_at_failure);
    RUN(bringup_rejects_bad_args);
    RUN(bringup_amsdu_builder);
    RUN(data_ring_init);
    RUN(data_tx_single_frame);
    RUN(data_tx_full_ring);
    RUN(data_tx_without_pci_read_op);
    RUN(data_tx_oversize);
    RUN(data_tx_complete_zero);
    RUN(data_tx_complete_one);
    RUN(data_tx_complete_wrap);
    RUN(data_rx_single_frame);
    RUN(data_rx_empty);
    RUN(data_rx_wrap);
    RUN(data_rx_bad_descriptor_length);
    RUN(data_rx_bad_type);
    RUN(data_rx_short_header);
    RUN(data_rx_header_only);
    RUN(data_rx_longer_than_descriptor);
    RUN(crypto_aes_decrypt);
    RUN(crypto_aes_unwrap);
    RUN(crypto_pbkdf2);
    RUN(wpa_pmk_passphrase);
    RUN(wpa_derive_ptk);
    RUN(wpa_handshake);
    RUN(wpa_retransmit_m1);
    RUN(wpa_mic_failure);
    RUN(wpa_replay);
    RUN(wpa_bad_frames);
    RUN(wpa_plaintext_gtk);
    RUN(wpa_kde_alt_types);
    RUN(wpa_send_failure);
    RUN(wpa_reset);
    RUN(wpa_init_validation);
    RUN(fwdl_single_block);
    RUN(fwdl_many_blocks);
    RUN(fwdl_crc_retry);
    RUN(fwdl_crc_exhausted);
    RUN(fwdl_doorbell_timeout);
    RUN(fwdl_bad_image);
    RUN(fwdl_wait_ready);
    RUN(dev_send_ok);
    RUN(dev_sequence_numbers);
    RUN(dev_fw_error);
    RUN(dev_bad_response);
    RUN(dev_timeout);
    RUN(dev_oversize);
    RUN(dev_late_interrupt);

    /* association */
    RUN(assoc_bytes);
    RUN(assoc_without_rsn);
    RUN(assoc_capinfo_masked);
    RUN(assoc_invalid);
    RUN(assoc_enospc);
    RUN(deauth_bytes);
    RUN(assoc_rsp_ok);
    RUN(assoc_rsp_failure_status);
    RUN(assoc_rsp_malformed);

    /* event ring */
    RUN(evt_init);
    RUN(evt_empty_acks_event_done);
    RUN(evt_single_event);
    RUN(evt_busy_until_released);
    RUN(evt_release_without_inflight);
    RUN(evt_wrap_around);
    RUN(evt_full_ring);
    RUN(evt_bad_type_recycled);
    RUN(evt_bad_descriptor_length);
    RUN(evt_truncated_header);
    RUN(evt_frame_longer_than_descriptor);
    RUN(crypto_aes);
    RUN(crypto_sha1);
    RUN(crypto_hmac_prf);
    RUN(crypto_const_time);

    /* station state machine */
    RUN(station_names);
    RUN(station_invalid_init);
    RUN(station_invalid_connect);
    RUN(station_happy_path);
    RUN(station_out_of_order_eapol);
    RUN(station_no_ap);
    RUN(station_bssid_pinned_mismatch);
    RUN(station_select_strongest_rssi);
    RUN(station_bssid_override);
    RUN(station_hidden_ssid);
    RUN(station_refuse_open);
    RUN(station_refuse_wpa1);
    RUN(station_refuse_wpa3);
    RUN(station_refuse_tkip);
    RUN(station_refuse_enterprise);
    RUN(station_refuse_psk_sha256);
    RUN(station_refuse_mfp_required);
    RUN(station_refuse_group_tkip);
    RUN(station_skips_unusable_ap);
    RUN(station_assoc_rejected_retry);
    RUN(station_backoff_exhaustion);
    RUN(station_scan_op_failure);
    RUN(station_assoc_op_failure);
    RUN(station_assoc_late_event);
    RUN(station_handshake_timeout);
    RUN(station_mic_failure);
    RUN(station_send_eapol_failure);
    RUN(station_install_ptk_failure);
    RUN(station_install_gtk_failure);
    RUN(station_gtk_absent);
    RUN(station_link_up_failure);
    RUN(station_link_lost_reconnect);
    RUN(station_link_lost_during_handshake);
    RUN(station_disconnect_states);
    RUN(station_reset_from_connected);
    RUN(station_restart_while_connected);
    return mv_test_summary();
}
