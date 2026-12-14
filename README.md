# ukern

**ukern**은 x86-64 기반의 소형 마이크로커널 연구 프로젝트다. 커널은 메모리 관리, CPU 예외·인터럽트, 스레드 스케줄링, 동기 IPC, 주소 공간 전환 같은 최소 메커니즘을 담당하고, 파일시스템·네트워크·장치 드라이버는 장기적으로 유저 모드 서버로 분리하는 것을 목표로 한다.

> 현재 기준: **M4 — CR3 기반 주소 공간 격리 프로토타입**. ARM64 Termux에서 x86-64 ELF 교차 빌드, Multiboot2 검사, QEMU BIOS 부팅을 수행한다. xAPIC, x2APIC, PIC/PIT fallback 세 플랫폼 구성에서 M4 통합 테스트가 통과했다. 범용 운영체제나 완성된 마이크로커널은 아니다.

## M4 구현 현황

| 영역 | 현재 구현 | 제한 |
|---|---|---|
| 부팅 | Multiboot2, 32-bit 진입, Long Mode, CR0.WP, NXE | 첫 1 GiB bootstrap identity map 유지 |
| GDT/TSS/IST | 64-bit GDT, TSS.RSP0, DF IST1, NMI IST2 | Ring 3 진입은 아직 없음 |
| 인터럽트 | CPU exceptions, PIC fallback, Local APIC timer, external IRQ handler registry | 실제 PCI/device driver와 IRQ-to-user-server 전달 미구현 |
| ACPI/APIC | RSDP/RSDT/XSDT/MADT, xAPIC MMIO, x2APIC MSR, IOAPIC | UEFI ACPI table handoff 미지원 |
| 타이머 | PIT channel 2 calibration, 100 Hz Local APIC timer, PIC/PIT fallback | HPET/TSC-deadline 미지원 |
| 스케줄러 | 선점형 Round Robin, per-thread CR3 선택, 고정 32 thread slots | 단일 CPU, per-CPU run queue/SMP 미구현 |
| 커널 스택 | 각 스레드에 독립된 RW/NX virtual stack page, 양옆 unmapped guard page | 최대 32개 고정 stack slots; stack cache/VM growth 없음 |
| 물리 메모리 | Multiboot2 memory map 기반 bitmap allocator, zero-fill, double-free 검출 | 최대 1 GiB 추적, next-fit scan |
| 가상 메모리 | 4-level walk, 4 KiB map/unmap/protect/translate, 2 MiB split, UC MMIO | 물리 allocator와 bootstrap map은 여전히 1 GiB 한계 |
| 주소 공간 | 16개 CR3 roots, private PML4[1] user branch, shared supervisor kernel branches, CR3 switch | Ring 0 worker로 검증; CPL3 isolation, syscall, ELF loader 미구현 |
| 페이지 회수 | user page free, empty PT/PD/PDPT pruning, address-space destroy guard | SMP TLB shootdown 및 inter-core VM mutation 미구현 |
| IPC | zero-buffer synchronous rendezvous, FIFO wait queue | capability 권한, timeout, cross-core 동기화 미구현 |

주소 공간은 가상 주소 `0x0000008000000000`부터 `0x0000010000000000`까지의 512 GiB PML4 slot을 독립 소유한다. 각 새 CR3는 현재 커널 PML4를 복사하고 그 slot만 비운다. 기존 supervisor 매핑은 공유하되, 사용자 페이지와 하위 테이블은 주소 공간별로 따로 만든다. VM 변경 API는 로컬 타이머 인터럽트로 중간 상태가 노출되지 않도록 irq-save 임계 구역을 사용하며, 페이지 테이블 할당 실패 시 빈 부분 트리를 회수한다.

## Termux 빌드 및 실행

Termux 호스트가 ARM64여도 Clang의 `x86_64-unknown-elf` 타깃으로 x86-64 커널을 교차 빌드한다.

필요 도구: clang, ld.lld, llvm-readelf, llvm-objcopy, llvm-nm, make, python3, qemu-system-x86_64.

    cd ~/pipeline/sandbox/mnemo/ukern
    make -j2        # kernel.elf 생성
    make check      # ELF 및 Multiboot2 header 검사
    make test       # xAPIC + x2APIC + legacy PIC/PIT 및 M4 VM-domain 테스트
    make run        # 기본 QEMU CPU에서 커널 실행
    make clean      # 생성물 제거

각 QEMU 구성은 다음 통합 완료 표식을 출력해야 한다.

    ALL M4 KERNEL SELF-TESTS PASSED

## M4에서 실제로 검증하는 것

1. 기존 M3의 ACPI/APIC, 인터럽트 핸들러, PIC/PIT fallback, IPC 및 선점형 스케줄러.
2. 사용자 주소 공간 두 개 생성, 독립 CR3 및 동일 VA에 대한 서로 다른 물리 페이지 매핑.
3. user/supervisor 경계, read-only/NX 및 W^X 검사, private user VA 범위 검사.
4. 동일한 가상 주소를 읽는 두 worker를 타이머 선점으로 번갈아 실행하고 실제 CR3 전환 확인.
5. 주소 공간 간 supervisor kernel mapping 공유, 동적 PML4 분기의 전체 루트 전파·회수, kernel stack guard pages 확인.
6. live thread가 참조하는 address space의 destroy를 거부하는지 확인.
7. 종료된 thread stack, user frames, 빈 페이지 테이블, address-space root를 회수하고 free-page accounting 검사.
8. 기존 xAPIC, x2APIC, APIC 비활성 PIC/PIT fallback 세 가지 CPU 구성 모두 QEMU 부팅.

QEMU 테스트는 x86-64 가상 CPU에서 실행한다. 테스트 전용 512-byte BIOS loader가 테스트용 Multiboot2 정보 블록을 만들어 커널의 실제 `_start` 진입점으로 전달한다. GRUB 동작 자체는 검증하지 않는다.

## 문서

- 세부 아키텍처와 불변식: `docs/ARCHITECTURE.md`
- QEMU 테스트 로더: `tools/qemu_boot/README.md`

## 다음 개발 단계

1. **M5 — user mode**: CPL3 진입, syscall/sysret, TSS.RSP0 전환, ELF64 loader, 첫 init task.
2. **M6 — capabilities**: CSpace, endpoint/memory/IRQ capability, derive/revoke 및 권한 검사.
3. **M7 — user servers**: IRQ 전달, 시리얼·타이머·메모리·VFS 서버.
4. **M8 — SMP**: AP bring-up, per-CPU run queue, spinlock/lock ordering, TLB shootdown, cross-core IPC.
5. **M9 — verification**: VM fuzzing, IPC 상태기계 property tests, scheduler stress tests, QEMU/GDB fault injection.

## 명확한 한계

- 이번 M4 주소 공간 격리는 서로 다른 CR3와 supervisor/user 페이지 권한을 구현·검증한 단계다. 테스트 thread는 아직 CPL0에서 실행된다. 악성 또는 신뢰하지 않는 사용자 코드에 대한 보안 경계는 Ring 3, syscall entry/exit, 커널 진입 검증이 완성되어야 성립한다.
- 각 주소 공간은 현재 커널의 supervisor PML4 branches를 공유한다. 부트 identity map을 제거하거나 완전한 higher-half direct map으로 전환하지 않았다.
- PCID는 사용하지 않는다. CR3 전환마다 non-global TLB entry가 flush된다. 단일 CPU이므로 SMP TLB shootdown은 미구현이다.
- NX가 없는 CPU에서는 guarded kernel stack allocator가 실패하도록 제한한다. 테스트 CPU는 NX를 지원한다.
- 주소 공간 pool은 16개, thread registry는 32개, guarded kernel stack slots는 32개로 고정되어 있다.
- MSI/MSI-X, PCI enumeration, 실제 장치 드라이버, HPET, TSC-deadline, UEFI configuration table의 RSDP 전달은 미구현이다.
- `make iso`는 `grub-mkrescue`가 필요하며 현재 Termux 환경에서 GRUB ISO 부팅은 검증하지 않았다.

ukern은 교육·연구용 커널 프로토타입이다. 실제 장비의 안정성·보안성·호환성을 보장하지 않는다. QEMU 같은 격리된 가상 머신에서 실험해야 한다.
