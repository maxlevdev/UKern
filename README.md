# ukern

**ukern**은 x86-64 기반의 소형 마이크로커널 연구 프로젝트다. 커널은 메모리 관리, CPU 예외·인터럽트, 스레드 스케줄링, 동기 IPC 같은 최소 메커니즘을 담당하고, 파일시스템·네트워크·장치 드라이버는 장기적으로 유저 모드 서버로 분리하는 것을 목표로 한다.

> 현재 기준: **M2 — 하드웨어 타이머 기반 선점형 커널 코어**. ARM64 Termux에서 x86-64 ELF 교차 빌드, Multiboot2 헤더 검사, 실제 QEMU 부팅 및 선점 스케줄러 통합 테스트를 통과했다. 범용 운영체제나 완성된 마이크로커널은 아니다.

## M2 구현 현황

| 영역 | 현재 구현 | 제한 |
|---|---|---|
| 부팅 | Multiboot2, 32-bit 진입, Long Mode, CR0.WP, NXE | 첫 1 GiB 임시 identity map |
| GDT/TSS | 64-bit GDT, TSS descriptor, TR=0x28, RSP0 관리 | Ring 3 전환 및 I/O bitmap 정책 미구현 |
| IST | Double Fault IST1, NMI IST2 전용 스택 | 예외 복구/진단 정책은 최소 수준 |
| IDT | CPU 예외 0–31, PIC IRQ 32–47, reschedule vector 48 | 외부 IRQ는 PIT 외에는 기본 마스크 |
| 타이머 | 8259 PIC remap + PIT 100 Hz tick | 레거시 PIC/PIT 기반; Local APIC timer 미구현 |
| 스케줄러 | 인터럽트 프레임 기반 Round Robin, 10 ms 선점 tick | 단일 CPU, 정적 32 thread, 스택 회수 미구현 |
| 임계 구역 | irq-save/restore, 인터럽트 중첩 방지 | SMP 락은 아직 필요 단계에 도달하지 않음 |
| 물리 메모리 | Multiboot2 memory map 기반 bitmap allocator | 최대 1 GiB 추적, next-fit scan |
| 가상 메모리 | 4-level walk, 4 KiB map/unmap/protect/translate, 2 MiB split | address-space 객체, TLB shootdown, PT reclamation 미구현 |
| 커널 보호 | NX, W^X, text RX / rodata R-NX / data RW-NX | 커널 바깥의 bootstrap identity map은 넓게 유지 |
| IPC | zero-buffer synchronous rendezvous, FIFO wait queue | capability 권한, timeout, SMP 동기화 미구현 |

## Termux 빌드

Termux 호스트가 ARM64여도 Clang의 x86_64-unknown-elf 타깃으로 x86-64 커널을 교차 빌드한다.

필요 도구:
- clang, ld.lld
- llvm-readelf, llvm-objcopy, llvm-nm
- make, python3
- QEMU의 qemu-system-x86_64

    cd ~/pipeline/sandbox/mnemo/ukern
    make -j2        # kernel.elf 생성
    make check      # ELF 및 Multiboot2 header 검사
    make test       # QEMU 부팅 + 자동 커널 검증
    make run        # QEMU에서 실행 (검증 후 halt)
    make clean      # 생성물 제거

make test의 마지막 출력은 다음이어야 한다.

    ALL M2 KERNEL SELF-TESTS PASSED

## M2에서 실제로 검증하는 것

1. Multiboot2 헤더 위치·정렬·체크섬 및 ELF64 x86-64 구조.
2. 물리 페이지의 고유성, zero-fill, free-page accounting.
3. 4-level VM map/translate/protect/unmap, W^X 차단, 2 MiB page split.
4. 커널 이미지 RX/R-NX/RW-NX 페이지 권한.
5. GDT/TSS descriptor, TR selector, RSP0, Double Fault/NMI IST 설정.
6. PIT IRQ tick으로 이루어지는 선점 문맥 전환.
7. yield()를 호출하지 않는 두 CPU-bound worker의 동시 진행.
8. 선점형 스케줄러 위에서의 IPC request/reply 네 차례.

QEMU 테스트는 실제 x86-64 가상 CPU에서 실행한다. 현재 Termux의 QEMU는 일반 Multiboot2 ELF에 -kernel을 바로 적용하지 않으므로, tools/qemu_boot/에 테스트 전용 512-byte BIOS loader를 둔다. 이 로더는 테스트용 Multiboot2 정보 블록을 만들어 커널의 실제 _start 진입점으로 전달한다. GRUB 동작 자체는 검증하지 않는다.

## 아키텍처 문서

- 아키텍처와 불변식: docs/ARCHITECTURE.md
- QEMU 테스트 로더: tools/qemu_boot/README.md

## 다음 개발 단계

1. **M3 — 현대 interrupt controller**: Local APIC, IOAPIC, APIC timer, spurious IRQ 및 EOI 정책, calibrated clock source.
2. **M4 — virtual memory domains**: 프로세스별 CR3, 주소 공간 객체, 페이지 테이블 회수, 커널 direct map 정리, guard-page stack.
3. **M5 — user mode**: syscall/sysret, TSS.RSP0 per-thread 갱신 완성, ELF64 loader, 첫 유저 init.
4. **M6 — capabilities**: CSpace, endpoint/memory/IRQ capability, derive/revoke 및 권한 검사.
5. **M7 — user servers**: IRQ 전달, 시리얼·타이머·메모리·VFS 서버.
6. **M8 — SMP**: AP bring-up, per-CPU run queue, spinlock/lock ordering, TLB shootdown, cross-core IPC.
7. **M9 — verification**: IPC 상태기계 property tests, scheduler stress tests, QEMU/GDB fault injection, fuzzing.

## 명확한 한계

- PIT/PIC는 M2에서 선점을 입증하기 위한 레거시 하드웨어 경로다. 현대 PC용 최종 interrupt controller가 아니다.
- 단일 CPU만 사용하며 timer interrupt가 thread를 선점할 수 있을 뿐, SMP 안전성을 제공하지 않는다.
- Thread table과 stack은 정적/고정 크기이며 종료된 thread의 stack 회수는 아직 없다.
- 유저 모드, syscall, 프로세스별 address space, capability 기반 보안은 미구현이다.
- 1 GiB identity map은 부트스트랩 convenience이며 최종 보안/메모리 레이아웃이 아니다.
- make iso는 grub-mkrescue 설치 환경에서만 생성할 수 있고 이 Termux 환경에서는 GRUB 부팅을 검증하지 못했다.

ukern은 교육·연구용 커널 프로토타입이다. 실제 장비의 안정성·보안성·호환성을 보장하지 않는다. QEMU 같은 격리된 가상 머신에서 실험해야 한다.
