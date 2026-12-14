# ukern

**ukern**은 x86-64 소형 마이크로커널 연구 프로젝트다. 메모리 관리, CPU 예외·인터럽트, 선점형 스케줄링, 동기 IPC, CR3 주소 공간, Ring 3 진입의 최소 메커니즘을 구현하고 QEMU에서 검증한다. 범용 운영체제 또는 보안 인증을 받은 커널은 아니다.

> **현재 마일스톤: M5.0.0 — CPL3 실행 및 최소 syscall 경계.** ARM64 Termux에서 x86-64 ELF를 교차 빌드하고 QEMU xAPIC, x2APIC, legacy PIC/PIT 구성에서 통합 테스트한다.

## 구현 현황

| 영역 | 구현 | 제한 |
|---|---|---|
| 부팅 | Multiboot2, Long Mode, CR0.WP, NXE | 테스트 BIOS loader가 Multiboot2 handoff를 모사; GRUB 부팅 미검증 |
| CPU tables | GDT, TSS.RSP0, DF/NMI IST, CPL3 selectors | FPU/SIMD context switching 미구현 |
| 인터럽트 | CPU exceptions, PIC, APIC timer, external IRQ registry | 사용자 예외 복구와 IRQ user-server 전달 미구현 |
| ACPI/APIC | MADT, xAPIC, x2APIC, IOAPIC, PIC/PIT fallback | PCI/MSI/MSI-X driver 미구현 |
| 스케줄러 | 선점형 Round Robin, CR3-aware context switch, deferred stack reap | 단일 CPU, 32개 고정 thread slot |
| 물리 메모리 | Multiboot2 map 기반 bitmap allocator, zero-fill, double-free 검출 | 첫 1 GiB만 추적 |
| 가상 메모리 | 4-level paging, 4 KiB mapping, 2 MiB split, W^X/NX, MMIO | PCID·SMP TLB shootdown 없음 |
| 주소 공간 | private user PML4 branch, shared supervisor mappings, CR3 switching, page-table reclamation | 16개 고정 address-space slot |
| 커널 스택 | per-thread RW/NX stack page와 양쪽 unmapped guard | 32개 고정 slot, NX 필요 |
| 사용자 모드 | IRETQ로 CPL3 진입, 별도 RX code/RW-NX stack, DPL3 `int 0x80` | smoke payload만 실행; 일반 ELF loader 없음 |
| syscall | `exit` 한 개: RAX=1, RDI=status | SYSCALL/SYSRET, copyin/copyout, syscall table 미구현 |
| IPC | FIFO synchronous rendezvous | capability, timeout, cross-core IPC 미구현 |

## 빌드와 테스트

```sh
cd ~/pipeline/sandbox/mnemo/ukern
make clean
make -j2
make check
make test
```

`make test`는 세 CPU 프로필을 각각 부팅한다.

- xAPIC: `qemu64,+nx,+apic,-x2apic`
- x2APIC: `qemu64,+nx,+apic,+x2apic`
- legacy: `qemu64,+nx,-apic`

각 실행은 다음 표식을 출력하고 QEMU debug-exit으로 종료해야 한다.

```text
ALL M5 KERNEL SELF-TESTS PASSED
```

M5 테스트는 기존 M4 주소 공간 격리·CR3 전환·페이지 회수·스케줄러·IPC 테스트를 유지하면서 실제 CPL3 태스크를 실행한다. user task는 IRETQ로 진입하고 RX user page에서 `int 0x80`을 호출해 exit status `0x55`를 전달한다. 커널은 저장된 CS의 RPL이 3인지 확인하고 해당 태스크를 종료 상태로 전환한 뒤 다른 커널 문맥으로 스케줄한다. 종료 후 커널 스택과 주소 공간이 회수된다.

## 아키텍처 문서

- `docs/ARCHITECTURE.md` — 페이지 테이블, 스케줄러, 권한 경계, 회수 정책
- `tools/qemu_boot/README.md` — 테스트 전용 BIOS loader와 QEMU 구성

## 남은 작업과 명시적 한계

M5는 Ring 3 진입과 하나의 최소 소프트웨어 인터럽트 syscall을 검증한 마일스톤이지, 사용자 프로그램을 범용 실행하는 운영체제가 아니다. 다음은 아직 구현되지 않았다.

1. ELF64 로더, argv/envp 초기 스택 구성, init task와 사용자 런타임
2. SYSCALL/SYSRET fast path 및 안전한 syscall entry trampoline
3. 사용자 주소 인자 검증과 copyin/copyout, 잘못된 syscall·사용자 page fault의 태스크 단위 종료 처리
4. capability 기반 endpoint/memory/IRQ 권한과 IPC 보안 모델
5. 사용자 모드 장치 서버, VFS, 파일시스템, 네트워크 스택
6. SMP AP bring-up, per-CPU scheduler, lock discipline, TLB shootdown
7. PCI enumeration, MSI/MSI-X, 실제 장치 드라이버, HPET/TSC-deadline
8. ELF fuzzing, VM/IPC property tests, GDB fault injection, 실기기 검증

특히 현재 사용자 예외와 지원하지 않는 syscall은 커널 panic으로 이어진다. 그러므로 이 빌드는 신뢰하지 않는 프로그램을 안전하게 실행할 수 있는 보안 경계로 간주하면 안 된다. 검증은 QEMU 가상 머신 안에서 수행해야 한다.
