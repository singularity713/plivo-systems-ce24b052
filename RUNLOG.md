# RUNLOG.md — Test Run Results

## Profile A (A_mild) — loss 2%, delay 10–40ms, dup 0.5%

| DELAY_MS | Miss Rate | Overhead | Result |
|----------|-----------|----------|--------|
| 60ms     | TBD       | TBD      | TBD    |
| 80ms     | TBD       | TBD      | TBD    |
| 40ms     | TBD       | TBD      | TBD    |

```
# Command:
python3 run.py --profile profiles/A.json --delay_ms 60 --duration 30
```

---

## Profile B (B_moderate) — loss 5%, delay 20–80ms, dup 1%

| DELAY_MS | Miss Rate | Overhead | Result |
|----------|-----------|----------|--------|
| 120ms    | TBD       | TBD      | TBD    |
| 100ms    | TBD       | TBD      | TBD    |
| 80ms     | TBD       | TBD      | TBD    |

```
# Command:
python3 run.py --profile profiles/B.json --delay_ms 100 --duration 30
```

---

## Tuning Notes

*(Fill in after running tests)*
