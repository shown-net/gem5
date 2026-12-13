# 模型图源

[模型主线](../README.md) · [整核流程](pipeline-overview.drawio) · [模型结构](spr-golden-cove-8457c.drawio) · [上游 DynInst](gem5-official-dyninst-pipeline.drawio)

专题图说明对应的工作路径和接口。图中简化的组件范围以各节源码为准。原始硬件参考和文章见 CPU 工程的[资料导航](../../../../../docs/platforms/third-party-web-references/geek-doc.cn/README.md)。

## 系统与流水线

- [branch-fetch-prefetch-modeling](architecture/branch-fetch-prefetch-modeling.drawio)
- [cache-hierarchy-modeling](architecture/cache-hierarchy-modeling.drawio)
- [coherence-protocol-modeling](architecture/coherence-protocol-modeling.drawio)
- [memory-consistency-modeling](architecture/memory-consistency-modeling.drawio)
- [ooo-core-modeling](architecture/ooo-core-modeling.drawio)
- [pipeline-modeling-hazards](architecture/pipeline-modeling-hazards.drawio)

## 处理器

- [on-die-interconnect](cpu/on-die-interconnect.drawio)

## 微架构

- [atomic-lock-cacheline-impl](microarch/atomic-lock-cacheline-impl.drawio)
- [branch-alias-predictor-conflict](microarch/branch-alias-predictor-conflict.drawio)
- [branch-prediction](microarch/branch-prediction.drawio)
- [branch-target-buffer-btb](microarch/branch-target-buffer-btb.drawio)
- [cache-bank-conflict](microarch/cache-bank-conflict.drawio)
- [cache-replacement-policies-lru](microarch/cache-replacement-policies-lru.drawio)
- [cache-slice-hash-addressing](microarch/cache-slice-hash-addressing.drawio)
- [cache-vipt-synonym-aliasing](microarch/cache-vipt-synonym-aliasing.drawio)
- [coherence-directory-vs-snoop](microarch/coherence-directory-vs-snoop.drawio)
- [coherence-write-invalidate-update](microarch/coherence-write-invalidate-update.drawio)
- [decoupled-frontend-fdip](microarch/decoupled-frontend-fdip.drawio)
- [dsb-lsd-decoder-switchover](microarch/dsb-lsd-decoder-switchover.drawio)
- [fence-memory-barrier-cost](microarch/fence-memory-barrier-cost.drawio)
- [fetch-redirect-recovery](microarch/fetch-redirect-recovery.drawio)
- [fetch-taken-branch-bubble](microarch/fetch-taken-branch-bubble.drawio)
- [fetch-target-queue-ftq](microarch/fetch-target-queue-ftq.drawio)
- [hardware-prefetcher-stride-stream](microarch/hardware-prefetcher-stride-stream.drawio)
- [hugepage-tlb-pressure](microarch/hugepage-tlb-pressure.drawio)
- [indirect-branch-prediction](microarch/indirect-branch-prediction.drawio)
- [indirect-branch-predictor-ittage](microarch/indirect-branch-predictor-ittage.drawio)
- [instruction-length-decoder-x86](microarch/instruction-length-decoder-x86.drawio)
- [invpcid-single-context-flush](microarch/invpcid-single-context-flush.drawio)
- [itlb-4k-aliasing-penalty](microarch/itlb-4k-aliasing-penalty.drawio)
- [itlb-miss-frontend-stall](microarch/itlb-miss-frontend-stall.drawio)
- [line-fill-buffer-intel](microarch/line-fill-buffer-intel.drawio)
- [loop-stream-detector-lsd](microarch/loop-stream-detector-lsd.drawio)
- [mshr-miss-status-register](microarch/mshr-miss-status-register.drawio)
- [pagewalk-cache-uc-entry](microarch/pagewalk-cache-uc-entry.drawio)
- [pcid-tlb-flush-savings](microarch/pcid-tlb-flush-savings.drawio)
- [predecode-bits-x86](microarch/predecode-bits-x86.drawio)
- [return-address-stack-ras](microarch/return-address-stack-ras.drawio)
- [snoop-filter-coherence-probe](microarch/snoop-filter-coherence-probe.drawio)
- [tage-branch-predictor](microarch/tage-branch-predictor.drawio)
- [tlb-hugepage-coexistence](microarch/tlb-hugepage-coexistence.drawio)
- [tlb-pagewalk-cache](microarch/tlb-pagewalk-cache.drawio)
- [tlb-shootdown-invalidation](microarch/tlb-shootdown-invalidation.drawio)
- [tlb-two-level-stlb-design](microarch/tlb-two-level-stlb-design.drawio)
- [uncore-ring-mesh-interconnect](microarch/uncore-ring-mesh-interconnect.drawio)
- [uop-cache-decode-frontend](microarch/uop-cache-decode-frontend.drawio)

## 访存顺序

- [invalidate-queue](memory-ordering/invalidate-queue.drawio)
- [memory-reordering](memory-ordering/memory-reordering.drawio)
- [store-buffer](memory-ordering/store-buffer.drawio)

## 缓存

- [cache-access-pipeline-timing](cache/cache-access-pipeline-timing.drawio)
- [cache-organization](cache/cache-organization.drawio)
- [cache-organization-access](cache/cache-organization-access.drawio)
- [cache-organization-addressing](cache/cache-organization-addressing.drawio)
- [cache-organization-mapping](cache/cache-organization-mapping.drawio)
- [directory-coherence-interconnect](cache/directory-coherence-interconnect.drawio)
- [i-cache](cache/i-cache.drawio)
- [inclusion-exclusion-nine](cache/inclusion-exclusion-nine.drawio)
- [llc-slicing-complex-addressing](cache/llc-slicing-complex-addressing.drawio)
- [mesi-false-sharing](cache/mesi-false-sharing.drawio)
- [mesi-protocol](cache/mesi-protocol.drawio)
- [nonblocking-miss-status-holding-registers](cache/nonblocking-miss-status-holding-registers.drawio)
- [page-table-translation](cache/page-table-translation.drawio)
- [prefetcher-hardware](cache/prefetcher-hardware.drawio)
- [replacement-policies-lru](cache/replacement-policies-lru.drawio)
- [tlb](cache/tlb.drawio)
- [write-policies-writeback](cache/write-policies-writeback.drawio)
