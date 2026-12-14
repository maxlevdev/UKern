# ukern — x86-64 마이크로 커널

커널은 **주소 공간 / 스레드 / IPC / 인터럽트 전달**만 한다. 드라이버·FS·네트워크는 전부 유저 서버.

## 현재 상태 (M0)
- Multiboot2 → 32비트 진입 → CPUID 롱모드 검사 → PAE/EFER.LME/PG → 64비트 (`arch/x86_64/boot.S`)
- GDT (커널/유저 세그먼트, STAR sysret 규약에 맞춘 순서), IDT 예외 0–31 (`isr.S`, `idt.c`)
- 비트맵 PMM (멀티부트 메모리맵 파싱, 커널·MBI 예약) (`pmm.c`)
- 협력형 스케줄러 + 컨텍스트 스위치 (`sched.c`, `switch.S`)
- 동기 랑데부 IPC 엔드포인트 (`ipc.c`) — 데모: client↔server 핑퐁

## 빌드/실행
    make            # kernel.elf
    make run        # grub-mkrescue + qemu (시리얼 출력)
기대 출력: `ukern: booted in long mode` → `pmm: ...` → client/server 3회 왕복 → `IPC rendezvous demo OK`

## 로드맵 (난이도 순)
1. **M1 고위 절반 커널 + 자체 페이지 테이블**: 4단계 페이징 API, 커널 힙(slab), 부트 1GiB 아이덴티티 제거, NX/WP
2. **M2 APIC + 타이머 + 선점**: LAPIC/IOAPIC, PIT/HPET 캘리브레이션, TSS+IST(#DF), 선점형 라운드로빈 (인터럽트 안전한 큐)
3. **M3 유저 모드**: syscall/sysret(STAR/LSTAR), 프로세스별 CR3, ELF 로더, 첫 유저 `init`
4. **M4 케이퍼빌리티**: 스레드별 CSpace, 엔드포인트/메모리/IRQ 캡 + 파생(derive)·회수(revoke), `call/reply` 패스트패스
5. **M5 유저 서버**: IRQ→IPC 전달, 유저 시리얼/타이머 서버, 메모리 서버(map/grant), VFS 서버
6. **M6 SMP**: AP 부팅(INIT-SIPI), per-CPU 런큐, 티켓/MCS 락, TLB shootdown, IPC 크로스 코어
7. **M7 형식 검증 지향**: IPC 상태기계 불변식 테스트, 퍼징(QEMU+gdbstub)

## 알려진 한계
- 인터럽트 비활성 + 단일 코어 전제라 락 없음 (M2에서 깨짐)
- 부팅 1GiB 아이덴티티 매핑 이상의 RAM은 미사용
- QEMU 부팅은 이 환경에서 미검증 (빌드/링크/멀티부트 헤더만 확인)
