/*
 * Adapted from the FastSim M9 gem5 collector, sourced from
 * a9ffeac:patches/spr-gem5-ftc-m9-default-20261202.patch.
 * SPDX-License-Identifier: BSD-3-Clause
 */
#ifndef __CPU_O3_PROBE_FST_NATIVE_ORACLE_HH__
#define __CPU_O3_PROBE_FST_NATIVE_ORACLE_HH__

#include <algorithm>
#include <type_traits>

#include "cpu/o3/probe/fst_thread_state.hh"
#include "cpu/o3/probe/perf_retirement.hh"
#include "mem/perf_cache_native.hh"
#include "mem/taotrace_response.hh"

namespace gem5::o3::fst_oracle
{

struct Window
{
    unsigned core;
    const std::string &directory, &source;
    uint64_t records, begin, start, end, macros, ownerUnknown;
    bool complete;
};

template<class Native>
inline retirement::NativeFacts
nativeFacts(const Native &native, bool resolved)
{
    retirement::NativeFacts facts;
    facts.resolved = resolved;
    const uint32_t forward = taoTraceNativeReasonMask(
        TaoTraceNativeTerminalReason::StoreForward);
    facts.store_forward = bool(native.terminalReasonMask & forward);
    // Mixed device/RAM service lacks an all-cache retired-load proof.
    facts.other_terminal = bool(native.terminalReasonMask & ~forward);
    facts.terminal_reason_mask = native.terminalReasonMask;
    facts.sequencer_shared = native.sequencerShared;
    facts.l1_final_mask = native.l1FinalMask;
    facts.service_expected = native.serviceExpected;
    facts.service_identity_ambiguous = native.serviceFactIdentityAmbiguous;
    retirement::addServiceFacts(facts, native.serviceFacts);
    facts.admissions = native.admissions;
    facts.responses = native.responses;
    facts.coalesced = native.coalesced;
    facts.hierarchy_requests = native.hierarchyRequests;
    facts.external_hits = native.externalHits;
    facts.external_misses = native.externalMisses;
    // Task 4: diagnosed lifecycle facts copied for every observation, not
    // only behind the strict parent-witness gate.
    facts.stale_serviced = native.staleServiced != 0;
    facts.repeated_response = native.responses > native.admissions;
    facts.accesses = native.hierarchy.accesses[0];
    facts.hits = native.hierarchy.hits[0];
    facts.tag_misses = native.hierarchy.tagMisses[0];
    facts.permission_upgrades = native.hierarchy.permissionUpgrades[0];
    facts.merged_misses = native.hierarchy.mergedMisses[0];
    facts.remote_supplies = native.hierarchy.remoteSupplies[0];
    facts.l2_accesses=native.hierarchy.accesses[1];
    facts.l2_hits=native.hierarchy.hits[1];
    facts.l2_tag_misses=native.hierarchy.tagMisses[1];
    facts.l2_other=native.hierarchy.permissionUpgrades[1]+native.hierarchy.mergedMisses[1]+native.hierarchy.remoteSupplies[1];
    facts.l3_accesses=native.hierarchy.accesses[2];
    facts.l3_hits=native.hierarchy.hits[2];
    facts.l3_tag_misses=native.hierarchy.tagMisses[2];
    facts.l3_other=native.hierarchy.permissionUpgrades[2]+native.hierarchy.mergedMisses[2]+native.hierarchy.remoteSupplies[2];
    facts.l3_merged_misses=native.hierarchy.mergedMisses[2];
    facts.l3_remote_supplies=native.hierarchy.remoteSupplies[2];
    facts.l2_permission_upgrades=native.hierarchy.permissionUpgrades[1];
    facts.l3_permission_upgrades=native.hierarchy.permissionUpgrades[2];
    facts.l1_late_prefetches=native.hierarchy.latePrefetches[0];
    facts.l2_late_prefetches=native.hierarchy.latePrefetches[1];
    facts.retiredMiss = native.retiredMiss;
    // A witness is attempt-level. Only expose it as a read-UOP diagnostic
    // when the complete lifecycle proves exactly one matching issuance.
    if constexpr (std::is_same_v<Native, TaoTraceNativeAccessRegistry::Snapshot>) {
        facts.other_terminal |= native.bypassAccepted != 0;
        facts.retired_incomplete_completions=native.retiredIncompleteCompletions;
        facts.retired_failed_request=native.retiredFailedRequest;
        facts.retired_failed_address=native.retiredFailedAddress;
        facts.retired_missing_levels=native.retiredMissingLevels;
        facts.retired_failed_alias_category=native.retiredFailedAliasCategory;
        facts.retired_failed_prepare_status=native.retiredFailedPrepareStatus;
        facts.retired_failed_prepare_invalidation=native.retiredFailedPrepareInvalidation;
        facts.retired_failed_levels=native.retiredFailedLevels;
        using retired_membership::FragmentEvidence;
        if (resolved && facts.store_forward && !facts.other_terminal) {
            FragmentEvidence f;f.store_forward_full=true;
            facts.membership_fragments.push_back(f);
        } else if (resolved && native.bypassAccepted && !native.admissions &&
                   native.terminalReasonMask==taoTraceNativeReasonMask(
                       TaoTraceNativeTerminalReason::DeviceBypassComplete) &&
                   !native.bypassProtocolErrors) {
            FragmentEvidence f;f.device_bypass=true;
            facts.membership_fragments.push_back(f);
        } else if (resolved && !native.squashed && !native.terminalReasonMask &&
                   !native.bypassAccepted && !native.attemptOverflow &&
                   native.attempts.size()==native.admissions &&
                   native.responses==native.admissions && native.issuanceClosed) {
            for (const auto &a : native.attempts) {
                FragmentEvidence f;
                f.identity_known=a.id || a.coalesced;
                f.attempts=a.coalesced ? 0 : 1;
                f.completions=a.completions;
                f.coalesced_follower=a.coalesced;
                f.coalesced_resident=a.resident;
                f.coalesced=a.coalesced;
                f.hierarchy_requests=a.coalesced ? 0 : 1;
                f.stale=native.staleServiced!=0;
                for(unsigned l=0;l<3;++l) {
                    f.accesses[l]=a.hierarchy.accesses[l];
                    f.hits[l]=a.hierarchy.hits[l];
                    f.tag_misses[l]=a.hierarchy.tagMisses[l];
                    f.permission_upgrades[l]=a.hierarchy.permissionUpgrades[l];
                    f.merged_misses[l]=a.hierarchy.mergedMisses[l];
                    f.remote_supplies[l]=a.hierarchy.remoteSupplies[l];
                }
                const unsigned chain=a.parentCount[0] ? 0 : 1;
                const bool witness=a.parentCount[chain]!=0;
                f.late_l1_parent=witness && chain==0;
                f.late_l2_parent=witness && chain==1;
                f.parent_llc_outcome=a.parentOutcome[chain];
                const unsigned reject=chain==0 ? native.l1ParentRejectMask :
                                                native.l2ParentRejectMask;
                f.parent_response_ambiguous=a.parentCount[chain]!=1 ||
                    a.parentOutcome[chain]<0 ||
                    (a.parentCount[0] && a.parentCount[1]);
                f.parent_reject_uniqueness=bool(reject&1);
                f.parent_reject_stale=bool(reject&2);
                facts.membership_fragments.push_back(f);
            }
        }
        // Registry-only diagnosed facts (the Request extension carries no
        // attempt uniqueness or oracle reject mask).
        facts.hierarchy_attempts = native.hierarchyAttemptCount;
        facts.hierarchy_completions = native.hierarchyCompletionCount;
        facts.hierarchy_attempt_id = native.hierarchyAttempt;
        facts.hierarchy_completion_attempt_id = native.hierarchyCompletionAttempt;
        facts.l1_parent_reject_mask = native.l1ParentRejectMask;
        facts.l2_parent_reject_mask = native.l2ParentRejectMask;
        if (resolved && !native.squashed && !native.terminalReasonMask &&
            !native.bypassAccepted && native.admissions == 1 && native.responses == 1 &&
            native.hierarchyRequests == 1 && native.coalesced == 0 &&
            native.hierarchyAttemptCount == 1 && native.hierarchyAttempt &&
            native.hierarchyCompletionCount == 1 &&
            native.hierarchyCompletionAttempt == native.hierarchyAttempt &&
            native.l2ParentWitnessCount == 1 &&
            native.l2ParentWitnessAttempt == native.hierarchyAttempt)
        {
            for (unsigned i=0; i<facts.l2_prefetch_parent_llc.size(); ++i)
                facts.l2_prefetch_parent_llc[i]=native.hierarchy.l2PrefetchParentLlc[i];
            for (unsigned i=0; i<facts.l2_prefetch_parent_sender.size(); ++i) {
                facts.l2_prefetch_parent_sender[i]=native.hierarchy.l2PrefetchParentSender[i];
                facts.l2_prefetch_parent_response[i]=native.hierarchy.l2PrefetchParentResponse[i];
            }
            facts.l2_prefetch_parent_sender_id=native.l2ParentSenderId;
        }
        // Independent L1D-begun chain: the follower demand merged into an
        // outstanding L0 prefetch TBE.  Same attempt-level uniqueness gate.
        if (resolved && !native.squashed && !native.terminalReasonMask &&
            !native.bypassAccepted && native.admissions == 1 && native.responses == 1 &&
            native.hierarchyRequests == 1 && native.coalesced == 0 &&
            native.hierarchyAttemptCount == 1 && native.hierarchyAttempt &&
            native.hierarchyCompletionCount == 1 &&
            native.hierarchyCompletionAttempt == native.hierarchyAttempt &&
            native.l1ParentWitnessCount == 1 &&
            native.l1ParentWitnessAttempt == native.hierarchyAttempt)
        {
            for (unsigned i=0; i<facts.l1_prefetch_parent_llc.size(); ++i)
                facts.l1_prefetch_parent_llc[i]=native.hierarchy.l1PrefetchParentLlc[i];
            for (unsigned i=0; i<facts.l1_prefetch_parent_sender.size(); ++i) {
                facts.l1_prefetch_parent_sender[i]=native.hierarchy.l1PrefetchParentSender[i];
                facts.l1_prefetch_parent_response[i]=native.hierarchy.l1PrefetchParentResponse[i];
            }
            facts.l1_prefetch_parent_sender_id=native.l1ParentSenderId;
        }
    }
    return facts;
}


inline void
write(const Window &window, const FstThreadState &threadState,
      const retirement::Ledger &ledger)
{
    const auto &tasks = threadState.group()->tasks;
    std::set<uint64_t> workload;
    std::set<int32_t> tids;
    for (const auto &entry : tasks) {
        const auto &task = entry.second;
        if (task.runtime_id && task.tgid) {
            workload.insert(task.task_id);
            tids.insert(task.pid);
        }
    }
    const auto scopes = ledger.snapshot(workload);
    const auto begin = window.begin;
    const bool common = window.complete && threadState.ownershipComplete();
    const bool records_match = scopes.physical.retired_uops == window.records - begin;
    const bool macros_match = scopes.physical.retired_macro_instructions == window.macros;
    const bool population_available = common && records_match && macros_match &&
        !scopes.physical.leading_incomplete_macros &&
        !scopes.physical.boundary_discontinuities;
    const auto owner_crossings = ledger.measuredOwnerCrossings();
    const bool owner_available = population_available && !window.ownerUnknown &&
        !owner_crossings;
    const bool population = population_available;
    const auto pending = ledger.pendingMeasured();
    const auto requests = perf_cache_native::observer().snapshot(window.core);

    {
        const std::string path = window.directory + "/oracle/perf-retirement-core" +
                                 std::to_string(window.core) + ".json";
        std::ofstream file(path);
        if (!file) throw std::runtime_error("cannot open perf retirement oracle");
        const auto write_scopes = [&](const retirement::Scopes &s, bool population,
                                      bool owners) {
            file << "{\"physical\":";
            retirement::writeCounts(file,s.physical,population);
            file << ",\"user\":";
            retirement::writeCounts(file,s.user,population);
            file << ",\"kernel\":";
            retirement::writeCounts(file,s.kernel,population);
            file << ",\"workload_task\":";
            retirement::writeCounts(file,s.workload_task,owners);
            file << ",\"other_task\":";
            retirement::writeCounts(file,s.other_task,owners);
            file << '}';
        };
        const std::string source = window.source;
        file << "{\"schema\":\"gem5-perf-retirement-v1\",\"oracle_only\":true,"
             << "\"fst_input\":false,\"unit\":\"architectural-retired-macro-instruction\","
             << "\"population_source\":\"gem5-o3-committed-DynInst\","
             << "\"source_classification\":\"native-ruby-service-facts\","
             << "\"perf_equivalence\":\"unverified\","
             << "\"population_contract\":\"task-oncpu-switch-entry-v1\","
             << "\"core_id\":" << window.core
             << ",\"source_file\":\"" << source << "\",\"source_record_count\":" << window.records
             << ",\"measurement_begin_ordinal\":" << begin
             << ",\"measurement_end_ordinal_exclusive\":" << window.records
             << ",\"common_start_tick\":" << window.start
             << ",\"common_end_tick\":" << window.end
             << ",\"common_cut_id\":\"first-core-target-common-end-v1\",\"task_ids\":[";
        bool first = true;
        for (const auto tid : tids) {
            if (!first) file << ',';
            first = false; file << tid;
        }
        file << "],\"capabilities\":{\"functional_macro_membership\":true,"
             << "\"owner_population\":true,\"scope_policy\":\"architectural-retirement-boundary-owner-and-CPL\","
             << "\"retired_uops_unit\":\"retiring-functional-records\","
             << "\"native_retired_uops_unit\":\"committed-DynInst-including-syscall-expansion\","
             << "\"syscall_macro_boundary\":\"native-last-microop\","
             << "\"scalar_source_policy\":\"complete-native-any-tag-miss-else-miss-parent-follower-else-L1\","
             << "\"store_forward\":\"full-native-terminal-local-source-no-retired-cache-miss-legacy-classification-separate\","
             << "\"coalesced_load\":\"native-FB-member-no-inherited-parent-misses\","
             << "\"incomplete_scope\":\"measured-functional-members-v2\","
             << "\"debug_prefix\":\"decoded-only-debug-controls-before-first-committed-member\","
             << "\"load_event_policy\":\"spr-software-prefetch-v1\","
             << "\"software_prefetch\":\"SPR-retired-load-L1-hit-no-retired-miss-independent-async-request\","
             << "\"special_ISA\":\"unverified-REP-gather-mask-fault-restart-MMIO-port-IO\","
             << "\"rom_boundary\":\"exact-x86-ROM-external-entry-symbol-no-open-macro\","
             << "\"rom_population\":\"functional-microcode-cost-preserved-external-hardware-entry-ineligible-memory-events\","
             << "\"rom_load_source\":\"exact-external-entry-no-macroop-excluded-other-ROM-fail-closed\","
             << "\"memory_event_eligibility_policy\":\"functional-retirement-v1\","
             << "\"precise_fault_prefix\":\"accepted-pagefault-context-PC-join-functional-origin-v2\","
             << "\"lower_service_policy\":\"typed-LLC-remote-HitM-hit-transient-merge-miss-v1\","
             << "\"speculative_request_events\":\"unavailable\","
             << "\"hierarchy_source\":\"ruby-slicc-controller-actions\","
             << "\"lifecycle_join\":\"context-id-inst-seq-num\"},\"scopes\":";
        write_scopes(scopes,population_available,owner_available);
        // Keep the measured observer facts visible when a structural gate fails,
        // without promoting them to an oracle. Auditors continue to consume only
        // the population-gated scopes above; raw diagnostics are never a fallback.
        file << ",\"raw_observation_diagnostics\":{\"diagnostic_only\":true,"
             << "\"population_validated\":" << (population_available ? "true":"false")
             << ",\"owner_validated\":" << (owner_available ? "true":"false")
             << ",\"scopes\":";
        write_scopes(scopes,true,true);
        file << '}';
        file << ",\"native_service_diagnostics\":";
        ledger.writeNativeDiagnostics(file);
        file << ",\"owners\":[";
        first = true;
        for (const auto &entry : ledger.owners()) {
            const auto found = std::find_if(tasks.begin(), tasks.end(),
                [&](const auto &candidate) {
                    return candidate.second.task_id == entry.first;
                });
            const auto *task = found == tasks.end() ? nullptr : &found->second;
            if (!first) file << ',';
            first = false;
            file << "{\"task_id\":" << entry.first << ",\"os_tid\":" << (task ? task->pid : -1)
                 << ",\"os_tgid\":" << (task ? task->tgid : 0)
                 << ",\"runtime_id\":" << (task ? task->runtime_id : 0)
                 << ",\"workload_task\":" << (workload.count(entry.first) ? "true" : "false")
                 << ",\"scopes\":";
            write_scopes(entry.second,owner_available && task, false);
            file << '}';
        }
        file << "],\"coverage\":{\"common_cut_complete\":" << (common ? "true" : "false")
             << ",\"kernel_stream_complete\":" << (common ? "true" : "false")
             << ",\"initial_owner\":" << (threadState.initialOwner() ? "true" : "false")
             << ",\"read_failures\":" << threadState.readFailures()
             << ",\"identity_failures\":" << threadState.identityFailures()
             << ",\"unretained_hook_events\":0"
             << ",\"owner_unknown\":" << window.ownerUnknown
             << ",\"observed_owner_crossing_macros\":" << owner_crossings
             << ",\"pending_native\":" << pending
             << ",\"target_drain_complete\":" << (common && !pending ? "true" : "false")
             << ",\"functional_records_match\":" << (records_match ? "true" : "false")
             << ",\"functional_macros_match\":" << (macros_match ? "true" : "false")
             << ",\"observed_leading_incomplete_macros\":" << scopes.physical.leading_incomplete_macros
             << ",\"observed_boundary_discontinuities\":" << scopes.physical.boundary_discontinuities
             << "}}\n";
        file.close();
        if (!file) throw std::runtime_error("failed writing perf retirement oracle");
    }
    {
        const std::string path=window.directory+"/oracle/perf-cache-core"+std::to_string(window.core)+".json";
        std::ofstream file(path);
        if (!file) throw std::runtime_error("cannot open perf cache native oracle");
        const std::string source=window.source;
        file << "{\"schema\":\"gem5-perf-cache-observations-v2\",\"oracle_only\":true,\"fst_input\":false,"
             << "\"evidence_source\":\"native-o3-ruby-observers\",\"contract_id\":\"spr-perf-cache-v2\","
             << "\"target_identity_source\":\"tao_trace/uarch_profile.json\","
             << "\"core_id\":" << window.core
             << ",\"source_file\":"; retirement::writeJsonString(file,source);
        file << ",\"source_record_count\":" << window.records
             << ",\"measurement_begin_ordinal\":" << begin
             << ",\"measurement_end_ordinal_exclusive\":" << window.records
             << ",\"common_start_tick\":" << window.start
             << ",\"common_end_tick\":" << window.end
             << ",\"common_cut_id\":\"first-core-target-common-end-v1\",\"task_ids\":[";
        bool first=true;
        for (const auto tid:tids) { if(!first) file << ','; first=false; file << tid; }
        file << "],\"observer\":{\"schema\":\"native-cache-request-observer-v2\",\"overflow\":" << requests.overflow
             << ",\"unknown_requests\":" << requests.unknown_kind+requests.unknown_identity
             << "},\"native_observer\":{\"schema\":\"native-cache-request-observer-v2\","
             << "\"retirement_filter\":false,\"bounded_by\":\"live-Sequencer-transactions\","
             << "\"diagnostic_encoding\":{\"request_kind\":[\"data_read\",\"rfo\",\"code_read\",\"software_prefetch\","
             << "\"hardware_prefetch\",\"hardware_prefetch_l1\",\"hardware_prefetch_l2\",\"hardware_prefetch_l3\",\"writeback\",\"unknown\"],\"lookup_facts\":[\"hit\",\"tag_miss\","
             << "\"permission_upgrade\",\"merged_miss\",\"remote_supply\"]},"
             << "\"event_context\":\"physical-event-edge-only-task-and-CPL-unavailable\","
             << "\"l2_miss_rule\":\"local-tag-miss-independent-of-eventual-supplier\","
             << "\"llc_miss_rule\":\"native-tag-miss-hardware-data-state-mapping-unverified\","
             << "\"hooks\":{\"sequencer_issue\":true,\"l1d_lookup\":true,\"private_l2_lookup\":true,\"llc_lookup\":true,"
             << "\"l1d_writeback\":true,\"private_l2_writeback\":true,"
             << "\"llc_writeback\":\"global-unattributed\",\"invalidations_received\":true,"
             << "\"merged_follower_typed\":true,\"hardware_prefetch_identity\":false},"
             << "\"inflight\":" << perf_cache_native::observer().inflight(window.core)
             << ",\"window_conservation\":{\"inflight_begin\":" << requests.inflight_begin
             << ",\"inflight_end\":" << requests.inflight_end
             << ",\"released\":" << requests.released
             << ",\"superseded\":" << requests.superseded
             << ",\"balance_residual\":" << requests.inflight_balance_residual << "},"
             << "\"invalidations\":{\"l1d\":" << requests.invalidations[0]
             << ",\"private_l2\":" << requests.invalidations[1]
             << ",\"llc\":" << requests.invalidations[2] << "},"
             << "\"llc_outgoing_writebacks_global\":{"
             << "\"total\":" << perf_cache_native::observer().globalWritebacks(2)
             << ",\"dirty\":" << perf_cache_native::observer().globalDirtyWritebacks(2) << "},"
             << "\"unassigned_origin_hooks_global\":" << perf_cache_native::observer().unassignedOrigins()
             << ",\"model_trials\":0,\"hardware_validated\":false,\"diagnostics_omitted\":"
             << perf_cache_native::observer().samplesOmitted(window.core)
             << ",\"diagnostics\":";
        perf_cache_native::observer().writeSamples(file,window.core);
        file << "},\"scopes\":{";
        const auto row=[&](const char *name,const retirement::Counts &c,bool context,bool physical) {
            const auto req=physical ? requests : perf_cache_native::Counts{};
            file << '"' << name << "\":{\"retired_macro_instructions\":" << c.retired_macro_instructions
                 << ",\"retirement_events\":{\"perf_retired_loads\":" << c.perf_retired_loads
                 << ",\"perf_retired_stores\":" << c.perf_retired_stores
                 << ",\"perf_l1d_load_hits\":" << c.independent_l1_hits
                 << ",\"perf_l1d_load_misses\":" << c.independent_l1_misses
                 << ",\"perf_l1d_load_fb_hits\":" << c.independent_fb_hits
                 << "},\"retirement_unknown\":{\"perf_retired_loads\":" << c.independent_retired_loads_unknown
                 << ",\"perf_retired_stores\":" << c.independent_retired_stores_unknown
                 << ",\"perf_l1d_load_hits\":" << c.independent_l1_hits_unknown
                 << ",\"perf_l1d_load_misses\":" << c.independent_l1_misses_unknown
                 << ",\"perf_l1d_load_fb_hits\":" << c.independent_fb_hits_unknown
                 << "},\"request_events\":{\"perf_l2_accesses\":" << req.l2_accesses()
                 << ",\"perf_l2_demand_misses\":" << req.l2_demand_misses()
                 << ",\"perf_l2_writebacks\":" << req.writebacks
                 << ",\"perf_llc_accesses_core\":" << req.llc_accesses()
                 << ",\"perf_llc_misses_core\":" << req.llc_tag_misses()
                 << "},\"private_l2_outgoing_writebacks\":" << req.writebacks
                 << ",\"request_primitives\":";
            perf_cache_native::writeCounts(file,req);
            file << ",\"retired_cache\":{\"schema\":\"retired-load-cache-v1\","
                 << "\"membership_policy\":\"" << retired_load::Policy << "\","
                 << "\"legacy_membership_policy\":\"retired-load-cache-membership-v1\","
                 << "\"hardware_equivalence\":\"unverified\",\"failures\":[";
            for(unsigned i=0;i<6;++i) {
                if(i) file << ',';
                file << c.membership_failures[i];
            }
            file << "],\"events\":{";
            file << "\"retired_loads\":{\"count\":" << c.perf_retired_loads << ",\"unknown\":" << c.independent_retired_loads_unknown << "}";
            file << ",\"retired_stores\":{\"count\":" << c.perf_retired_stores << ",\"unknown\":" << c.independent_retired_stores_unknown << "}";
            retirement::writeMembershipEvents(file,c);
            file << "}}";
            file << ",\"event_capabilities\":{";
            const auto retired=[&](const char *field,uint64_t unknown,bool service,bool isa) {
                file << '"' << field << "\":{\"macro_units\":" << (population ? "true":"false")
                     << ",\"isa_membership\":" << (isa ? "true":"false")
                     << ",\"retirement_context\":" << (context ? "true":"false")
                     << ",\"roi_edges\":" << (population ? "true":"false");
                if(service) file << ",\"member_service_facts\":" << (!unknown ? "true":"false")
                                 << ",\"source_qualification\":false";
                file << '}';
            };
            retired("perf_retired_loads",c.independent_retired_loads_unknown,false,!c.independent_retired_loads_unknown);
            file << ',';
            retired("perf_retired_stores",c.independent_retired_stores_unknown,false,!c.independent_retired_stores_unknown);
            file << ',';
            const bool isa=!c.independent_retired_loads_unknown;
            retired("perf_l1d_load_hits",c.independent_l1_hits_unknown,true,isa); file << ',';
            retired("perf_l1d_load_misses",c.independent_l1_misses_unknown,true,isa); file << ',';
            retired("perf_l1d_load_fb_hits",c.independent_fb_hits_unknown,true,isa);
            static const char *fields[]={"perf_l2_accesses","perf_l2_demand_misses","perf_l2_writebacks",
                                        "perf_llc_accesses_core","perf_llc_misses_core"};
            for(const auto field:fields) {
                file << ",\"" << field << "\":{\"event_context\":false,\"roi_edges\":"
                     << (common ? "true":"false")
                     << ",\"merge_policy\":false,\"retry_policy\":false,\"data_reads\":false,\"rfo\":false,"
                     << "\"code_reads\":false,\"speculative_code\":false,\"speculative_data\":false,"
                     << "\"software_prefetch\":false,\"hardware_prefetch_l1_l2\":false,"
                     << "\"core_origin_filter\":false,\"llc_data_state_mapping\":false,"
                     << "\"writeback_observer\":" << (physical ? "true":"false")
                     << ",\"writeback_direction_mapping\":false}";
            }
            file << "}}";
        };
        row("physical",scopes.physical,population,true); file << ',';
        row("user",scopes.user,population,false); file << ',';
        row("kernel",scopes.kernel,population,false); file << ',';
        row("workload_task",scopes.workload_task,owner_available,false); file << ',';
        row("other_task",scopes.other_task,owner_available,false);
        file << "}}\n";
        file.close();
        if(!file) throw std::runtime_error("failed writing perf cache native oracle");
    }
}

} // namespace gem5::o3::fst_oracle

#endif
