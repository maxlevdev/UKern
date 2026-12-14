# ukern

**ukern**은 x86-64 기반의 소형 마이크로커널 연구 프로젝트다. 커널은 메모리 관리, CPU 예외·인터럽트, 스레드 스케줄링, 동기 IPC 같은 최소 메커니즘을 담당하고, 파일시스템·네트워크·장치 드라이버는 장기적으로 유저 모드 서버로 분리하는 것을 목표로 한다.

> 현재 기준: **M3 — ACPI 기반 APIC 인터럽트 코어**. ARM64 Termux에서 x86-64 ELF 교차 빌드, Multiboot2 검사, QEMU BIOS 부팅, xAPIC/x2APIC 및 PIC/PIT fallback 타이머 선점 통합 테스트를 수행한다. 범용 운영체제나 완성된 마이크로커널은 아니다.

## M3 구현 현황

| 영역 | 현재 구현 | 제한 |
|---|---|---|
| 부팅 | Multiboot2, 32-bit 진입, Long Mode, CR0.WP, NXE | 첫 1 GiB 임시 identity map |
| GDT/TSS | 64-bit GDT, TSS descriptor, TR=0x28, RSP0 관리 | Ring 3 전환 및 I/O bitmap 정책 미구현 |
| IST | Double Fault IST1, NMI IST2 전용 스택 | 예외 복구/진단 정책은 최소 수준 |
| IDT | CPU 예외 0–31, legacy IRQ 32–47, reschedule 48, APIC timer 49, device IRQ 0x50–0xef, spurious 255 | 장치별 핸들러 등록 API는 있으나 실제 장치 드라이버는 아직 없음 |
| ACPI | EBDA/BIOS 영역 RSDP 탐색, RSDT/XSDT, checksum, MADT 파싱 | legacy firmware memory scan 중심; UEFI configuration table 미지원 |
| Local APIC | xAPIC MMIO 및 x2APIC MSR 모드, TPR/SVR/EOI, LVT 마스킹 | BSP 단일 CPU; AP bring-up 미구현 |
| IOAPIC | MADT IOAPIC 탐색, redirection entry 마스킹, ISA override, GSI/ISA 라우팅 API | 모든 pin 기본 masked; handler 등록 전 모든 unmask 경로 차단; 장치 드라이버 미구현 |
| 타이머 | Local APIC periodic timer, PIT channel 2 기반 10 ms calibration | PIT channel 2 calibration; TSC-deadline/HPET 미지원 |
| fallback | Local APIC 사용 불가 시 8259 PIC + PIT | fallback은 호환성 경로 |
| 스케줄러 | 인터럽트 프레임 기반 Round Robin, 10 ms 선점 tick | 단일 CPU, 정적 32 thread, 스택 회수 미구현 |
| 임계 구역 | irq-save/restore, 인터럽트 중첩 방지 | SMP 락은 아직 구현 전 |
| 물리 메모리 | Multiboot2 memory map 기반 bitmap allocator | 최대 1 GiB 추적, next-fit scan |
| 가상 메모리 | 4-level walk, 4 KiB map/unmap/protect/translate, 2 MiB split, UC MMIO mapping | address-space 객체, TLB shootdown, PT reclamation 미구현 |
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
    make test       # QEMU에서 xAPIC + x2APIC + PIC/PIT fallback 검증
    make run        # 기본 QEMU CPU에서 커널 실행
    make clean      # 생성물 제거

make test는 세 CPU 구성(xAPIC, x2APIC, APIC 비활성 fallback)에서 각각 통합 완료 표식을 확인한다.

    ALL M3 KERNEL SELF-TESTS PASSED

## M3에서 실제로 검증하는 것

1. Multiboot2 헤더 위치·정렬·체크섬 및 ELF64 x86-64 구조.
2. 물리 페이지의 고유성, zero-fill, free-page accounting.
3. 4-level VM map/translate/protect/unmap, W^X 차단, 2 MiB page split.
4. 커널 이미지 RX/R-NX/RW-NX 페이지 권한.
5. TSS descriptor, RSP0, Double Fault/NMI IST 및 IDT vector 49/255.
6. ACPI RSDP와 MADT checksum/table bounds, Local APIC 주소, IOAPIC 및 ISA interrupt override 탐색.
7. xAPIC 또는 x2APIC Local APIC 초기화, IOAPIC 모든 redirection pin 마스킹, IRQ1 masked route 구성. APIC 비활성 CPU의 8259 PIC/PIT fallback도 별도 QEMU 부팅으로 확인.
8. 외부 IRQ vector 0x50–0xef의 ISR stub 및 handler 등록·호출·카운터. 미등록 handler를 대상으로 IOAPIC unmask가 거부되는지 검사.
9. PIT channel 2로 APIC timer count를 보정한 뒤 100 Hz periodic timer interrupt 실행.
10. APIC EOI 처리, spurious vector 255의 IDT 경로(EOI 없이 반환).
11. APIC timer IRQ에 의한 선점 문맥 전환과 yield()를 호출하지 않는 두 CPU-bound worker의 진행.
12. 선점형 스케줄러 위에서 IPC request/reply 네 차례.

QEMU 테스트는 실제 x86-64 가상 CPU에서 실행한다. 테스트 전용 512-byte BIOS loader가 테스트용 Multiboot2 정보 블록을 만들어 커널의 실제 _start 진입점으로 전달한다. GRUB 동작 자체는 검증하지 않는다.

## 아키텍처 문서

- 아키텍처와 불변식: docs/ARCHITECTURE.md
- QEMU 테스트 로더: tools/qemu_boot/README.md

## 다음 개발 단계

1. **M4 — virtual memory domains**: 프로세스별 CR3, 주소 공간 객체, 페이지 테이블 회수, 커널 direct map 정리, guard-page stack.
2. **M5 — user mode**: syscall/sysret, TSS.RSP0 per-thread 갱신 완성, ELF64 loader, 첫 유저 init.
3. **M6 — capabilities**: CSpace, endpoint/memory/IRQ capability, derive/revoke 및 권한 검사.
4. **M7 — user servers**: IRQ 전달, 시리얼·타이머·메모리·VFS 서버.
5. **M8 — SMP**: AP bring-up, per-CPU run queue, spinlock/lock ordering, TLB shootdown, cross-core IPC.
6. **M9 — verification**: IPC 상태기계 property tests, scheduler stress tests, QEMU/GDB fault injection, fuzzing.

## 명확한 한계

- IOAPIC redirection entry는 기본적으로 모두 마스킹된다. handler 등록 전 unmask를 거부하며, IRQ1 masked test route만 구성한다. 실제 키보드/장치 인터럽트 전달은 아직 활성화하지 않는다.
- MSI/MSI-X, PCI enumeration, HPET, TSC-deadline timer, ACPI MADT 외의 고급 플랫폼 테이블은 미구현이다.
- ACPI 검색은 EBDA 및 0xE0000–0xFFFFF BIOS 영역에 의존한다. UEFI configuration table에서 RSDP를 받는 경로는 아직 없다.
- Local APIC 타이머는 PIT channel 2의 약 10 ms 구간으로 보정한다. PIT channel 0은 fallback용으로 남아 있다.
- 단일 CPU만 사용하며 APIC 초기화가 곧 SMP 지원을 의미하지 않는다.
- Thread table과 stack은 정적/고정 크기이며 종료된 thread의 stack 회수는 아직 없다.
- 유저 모드, syscall, 프로세스별 address space, capability 기반 보안은 미구현이다.
- 1 GiB identity map은 부트스트랩 convenience이며 최종 보안/메모리 레이아웃이 아니다.
- make iso는 grub-mkrescue 설치 환경에서만 생성할 수 있고 이 Termux 환경에서는 GRUB 부팅을 검증하지 못했다.

ukern은 교육·연구용 커널 프로토타입이다. 실제 장비의 안정성·보안성·호환성을 보장하지 않는다. QEMU 같은 격리된 가상 머신에서 실험해야 한다.
