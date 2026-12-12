# `ffi_struct.lolli` — C-структуры: layout, выравнивание, `gettimeofday`

| | |
|---|---|
| 📁 Исходник | [`examples/ffi_struct.lolli`](../../examples/ffi_struct.lolli) — 43 строки |
| 🎓 Уровень | продвинутый |
| 🖥 Среда | консоль, Linux (libc) |
| 🏷 Темы | `ffi.struct`, поля и коды типов, `size`/`align`/`offset`/`fields`, `new`/`get`/`set`/`free`, padding |

**Навигация:** [📖 Каталог примеров](../../README.md#-каталог-примеров) · [📚 Справочник library.md](../../library.md) · [⬅️ Назад: ffi_qsort](ffi_qsort.md) · [➡️ Далее: ffi_callback](ffi_callback.md)

---

## 1. Что делает

Учит описывать layout C-структур прямо в скрипте и работать с ними как
с объектами. Три теста:

1. **`Point { int x, y; }`** — простейшая структура: метаданные (size=8,
   align=4, offsets 0/4), создание, запись/чтение полей, освобождение.
2. **`struct timeval`** — реальная структура из libc: передаём её в
   `gettimeofday(tv, null)` и читаем секунды/микросекунды.
3. **`Mix { char c; int i; double d; }`** — демонстрация **выравнивания**:
   offsets 0/4/8, size 16 (3 байта padding после char).

## 2. Как запустить

```bash
./lolli examples/ffi_struct.lolli
```

Реальный вывод (tv_sec/tv_usec — текущее время):

```text
Point.size() = 8
Point.align() = 4
Point.offset(x) = 0
Point.offset(y) = 4
Point.fields() = [x, y]
p.x = 10
p.y = -20

TimeVal.size() = 16
gettimeofday rc = 0
tv_sec = 1797099106
tv_usec = 418030

Mix layout (c:0, i:4, d:8, size:16):
  c offset = 0
  i offset = 4
  d offset = 8
  size = 16
  c = 65
  i = 12345
  d = 3.14
```

## 3. Как устроен

```text
строки 1–14    Point: описание → метаданные → new/set/get/free
строки 16–26   TimeVal: описали timeval → вызвали gettimeofday → прочитали поля
строки 28–43   Mix: layout с padding → проверка offsets → запись/чтение разных типов
```

Описание структуры — список пар `[имя_поля, код_типа]`:

```lolli
let Point = ffi.struct([["x","i"], ["y","i"]])
```

Результат — значение типа `struct` с методами. Память под экземпляр
(`Point.new()`) — сырая, вне GC, освобождается `Point.free(p)`.

## 4. Что за что отвечает в коде

| Строки | Код | За что отвечает |
|---|---|---|
| 2 | `ffi.struct([["x","i"],["y","i"]])` | Строит `ObjStruct`: имена полей, коды типов, вычисленные offsets, size, alignment. Выравнивание — как у C-компилятора на этой платформе. |
| 3–7 | `size()`, `align()`, `offset("y")`, `fields()` | Метаданные layout: 8 байт, выравнивание 4, y на смещении 4, список имён. |
| 9–12 | `Point.new()` / `Point.set(p,"x",10)` / `Point.get(p,"x")` | `new` — zeroed-память размера size (calloc), возвращает `ptr`. `set`/`get` пишут/читают по offset с нужным кодом типа. |
| 14 | `Point.free(p)` | Освобождение экземпляра. |
| 17–18 | `ffi.struct([["tv_sec","l"],["tv_usec","l"]])` | timeval: два int64 (`time_t` и `suseconds_t` — long на LP64). size=16. |
| 21–22 | `ffi.call(libc, "gettimeofday", "i", ["p","p"], tv, null)` | C-функция заполняет структуру по указателю. Второй аргумент (timezone) — `null` → NULL. |
| 24–25 | `TimeVal.get(tv, "tv_sec")` | Чтение заполненных полей — Unix-время с микросекундами. |
| 29 | `ffi.struct([["c","b"],["i","i"],["d","d"]])` | Mix: char(1) + padding(3) + int(4) + double(8) = 16. |
| 31–35 | проверка offsets | Наглядная демонстрация padding: `i` начинается с 4, а не с 1. |
| 37–42 | set/get разных типов | `b` — int8 (65='A'), `i` — int32, `d` — double (3.14). Каждый код читается/пишется своим размером. |

### Как вычисляется layout

Алгоритм в `ffi.c` повторяет правила C:

```text
offset = 0
для каждого поля:
    offset = округлить_вверх(offset, align(тип))
    поле.offset = offset
    offset += size(тип)
size = округлить_вверх(offset, max_align)
```

Поэтому `char` (align 1) → offset 0, `int` (align 4) → offset 4,
`double` (align 8) → offset 8, итог 16 (кратно 8).

## 5. Ключевые понятия

- [`ffi.struct` и методы struct](../../library.md#модуль-ffi).
- [Коды типов FFI](../../library.md#коды-типов-ffi).
- [Модуль ptr](../../library.md#модуль-ptr) — альтернатива: тот же timeval можно собрать вручную через `ptr.alloc` + `set_i64`.
- [ffi_qsort](ffi_qsort.md) — указатели в действии.

## 6. Упражнения

1. Опишите `struct timespec { long tv_sec; long tv_nsec; }` и вызовите `clock_gettime(0, ts)` (CLOCK_REALTIME=0).
2. Соберите «вложенную» структуру вручную: выделите память, положите внутреннюю структуру по смещению через `ptr.add`.
3. Проверьте `Mix.offset` на порядке `[["d","d"],["c","b"],["i","i"]]` — offsets станут 0/8/12, size 16.
4. Прочитайте `struct utsname` через `uname()` — поля-массивы char читайте через `ptr.get_str(ptr.add(p, offset))`.

## 7. Подводные камни

- Вложенные структуры, union и битовые поля **не поддерживаются** —
  только скалярные поля и указатели; вложенность собирается вручную.
- Возврат структур **по значению** из FFI не поддерживается — только
  через указатель-аргумент (как gettimeofday).
- Код `"l"` — это int64; на платформах, где `long` 32-битный, layout
  будет отличаться. Сверяйтесь с `ffi.sizeof`.
- Экземпляры (`new`) вне GC: забыли `free` — утечка.
