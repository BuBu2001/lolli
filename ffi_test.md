# `ffi_test.lolli` — FFI: вызов C-функций через libffi

| | |
|---|---|
| 📁 Исходник | [`examples/ffi_test.lolli`](../../examples/ffi_test.lolli) — 42 строки |
| 🎓 Уровень | продвинутый |
| 🖥 Среда | консоль, Linux (libc.so.6, libm.so.6) |
| 🏷 Темы | `ffi.load`, `ffi.call`, коды типов, `ffi.errno`, `ffi.sizeof`, `ffi.sym`, float vs double |

**Навигация:** [📖 Каталог примеров](../../README.md#-каталог-примеров) · [📚 Справочник library.md](../../library.md) · [⬅️ Назад: stage4](stage4.md) · [➡️ Далее: ffi_qsort](ffi_qsort.md)

---

## 1. Что делает

Базовый тур по FFI (Foreign Function Interface) — механизму вызова функций
из динамических библиотек прямо из скрипта, без компиляции обёрток:

1. Загрузка `libc.so.6` через `ffi.load`.
2. `puts` — строковый аргумент, возврат int.
3. `strlen` — возврат `size_t` (код `"z"`).
4. `abs` — int-аргумент.
5. `printf` — 4 аргумента (демонстрация N-арности).
6. `open` несуществующего файла → чтение `errno`.
7. `ffi.sizeof` — размеры типов C.
8. `libm`: `cos`, `pow` (double).
9. `cosf` — float-вариант (важно не путать f и d!).
10. `ffi.sym` — прямой указатель на функцию и вызов по нему.

## 2. Как запустить

```bash
./lolli examples/ffi_test.lolli
```

Реальный вывод (адреса будут другими):

```text
1. Загружаем libc:
  Handle: ptr(0x7f04f4fc7fb0)

2. puts() — 1 строковый аргумент, ret int:
Hello from C! (via puts)
  puts returned: 25

3. strlen() — 1 строковый аргумент, ret size_t:
  strlen('Hello') = 5

4. abs() — 1 int, ret int:
  abs(-42) = 42

5. printf — 4 аргумента (N-арность):
  a=10, b=20, c=30

6. open() на несуществующем файле -> errno:
  fd = -1  errno = 2

7. sizeof:
  int   = 4
  long  = 8
  double= 8
  void* = 8

8. libm: cos и pow (double):
  cos(0.0) = 1
  pow(2,10) = 1024

9. cosf (float, не double):
  cosf(0.0f) = 1

10. ffi.sym -> прямой указатель на функцию:
  strlen_ptr = ptr(0x7f04f4efda00)
  strlen('abc') через ptr = 3
```

## 3. Как устроен

```text
строки 1–3     ffi.load → handle (тип ptr)
строки 5–7     puts:    call(handle, "puts", "i", ["s"], строка)
строки 9–11    strlen:  ret "z" (size_t)
строки 13–14   abs:     ["i"] → int
строки 16–18   printf:  4 аргумента, форматная строка C
строки 20–22   open:    провал → ffi.errno() == 2 (ENOENT)
строки 24–28   ffi.sizeof по кодам типов
строки 30–33   libm: double-функции
строки 35–36   cosf: float-функция
строки 38–42   ffi.sym → ptr → call(ptr, null, …)
```

Сигнатура главного инструмента:

```lolli
ffi.call(handle, имя_функции, код_возврата, [коды_аргументов], арг1, арг2, …)
```

## 4. Что за что отвечает в коде

| Строки | Код | За что отвечает |
|---|---|---|
| 2 | `ffi.load("libc.so.6")` | `dlopen` библиотеки; возвращает `ptr` — непрозрачный handle. Ошибка загрузки → исключение. |
| 6 | `ffi.call(libc, "puts", "i", ["s"], "Hello…")` | `dlsym` находит символ, libffi собирает вызов: `"s"` — C-строка (`char*`), `"i"` — int32 возврат. Строка LoLLI автоматически передаётся как `char*`. |
| 10 | `ffi.call(libc, "strlen", "z", ["s"], "Hello")` | `"z"` — size_t (uint64). Возврат приходит как int LoLLI. |
| 14 | `ffi.call(libc, "abs", "i", ["i"], -42)` | int-аргумент усекается до int32 — следите за диапазонами. |
| 17–18 | `printf` с `["s","i","i","i"]` | Произвольное число аргументов; формат `%d` ожидает именно int32 — коды должны совпадать с форматом, иначе мусор/крах. |
| 21–22 | `open(…, 0)` + `ffi.errno()` | Вызов вернул −1; `errno` — глобальная переменная C, читается сразу после вызова. 2 = ENOENT. |
| 25–28 | `ffi.sizeof("i"/"l"/"d"/"p")` | Размеры типов на текущей платформе (LP64: long=8, ptr=8). |
| 31–33 | `cos`, `pow` с `"d"` | double-функции libm; аргументы приводятся к double. |
| 36 | `cosf` с `"f"` | float32-вариант. Передача double в float-функцию (или наоборот) — классическая ошибка FFI: ABI разный. |
| 39–42 | `ffi.sym(libc, "strlen")` → `ffi.call(ptr, null, …)` | Альтернативный путь: сначала указатель на функцию, потом вызов по указателю (имя не нужно, второй аргумент `null`). |

### Коды типов FFI (полная таблица — в library.md)

| Код | Тип C | Код | Тип C |
|---|---|---|---|
| `v` | void | `i` / `I` | int32 / uint32 |
| `b`/`c` | int8 (char) | `l` / `L` | int64 / uint64 |
| `B`/`?` | uint8 | `f` / `d` | float / double |
| `h` / `H` | int16 / uint16 | `s` | char* (строка) |
| `z` / `Z` | size_t / ssize_t | `p`/`*` | void* (указатель) |

## 5. Ключевые понятия

- [Модуль ffi](../../library.md#модуль-ffi) — все функции и коды типов.
- [Модуль ptr](../../library.md#модуль-ptr) — память под указатели (нужна в следующих примерах).
- [ffi_qsort](ffi_qsort.md) — callback в C; [ffi_struct](ffi_struct.md) — структуры; [ffi_callback](ffi_callback.md) — сигналы; [ffi_cxx](ffi_cxx.md) — C++.

## 6. Упражнения

1. Вызовите `getpid()` из libc и сравните с `process.pid()`.
2. Вызовите `sqrt` из libm и сравните с `math.sqrt`.
3. Через `ffi.call(libc, "getenv", "s", ["s"], "HOME")` получите строку C — чем она отличается от `os.getenv`?
4. Намеренно передайте `"d"` в `abs` — посмотрите, что вернётся (и почему так делать нельзя).

## 7. Подводные камни

- **FFI небезопасен**: неверные коды типов, размеры буферов или форматные
  строки могут уронить процесс. GC LoLLI не защищает C-память.
- `ffi.call` с `ptr`-аргументами ожидает значения типа `ptr` (из `ptr.alloc`,
  `ffi.sym`, handle библиотеки), а не int.
- Строки передаются как `char*` без копии на время вызова — не храните
  указатель на строку дольше вызова.
- Имена библиотек платформозависимы: `libc.so.6` — Linux; на macOS было бы `libSystem.B.dylib`.
