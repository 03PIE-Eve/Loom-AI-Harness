# supertinycron

Harness privately links the unmodified C implementation and its header at commit `cd1a408cfbcd539a7696d2985ee1cc9b81b5207e`. The independent plugin package includes its Apache-2.0 license. The repository copies `ccronexpr.c`, `ccronexpr.h` and `LICENSE.txt` from that tree. The build works offline. [Pinned upstream source](https://github.com/exander77/supertinycron/tree/cd1a408cfbcd539a7696d2985ee1cc9b81b5207e)

The parser expands the numeric Cron fields for the Harness civil-time resolver. That resolver supplies the per-rule IANA zone, combines the Vixie day selectors and preserves a single UTC identity across repeated local times. [Harness calendar design](../../src/calendar-design.md)
