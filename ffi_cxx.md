# `ffi_cxx.lolli` — C++: деманглинг имён и загрузка libstdc++

| | |
|---|---|
| 📁 Исходник | [`examples/ffi_cxx.lolli`](../../examples/ffi_cxx.lolli) — 35 строк |
| 🎓 Уровень | продвинутый |
| 🖥 Среда | консоль, Linux (libstdc++.so.6) |
| 🏷 Темы | `ffi.demangle`, `ffi.load_cxx`, mangled-имена Itanium ABI, `ffi.sym` |

**Навигация:** [📖 Каталог примеров](../../README.md#-каталог-примеров) · [📚 Справочник library.md](../../library.md) · [⬅️ Назад: ffi_callback](ffi_callback.md) · [➡️ Далее: mini](mini.md)

---

## 1. Что делает

Две возможности для работы с C++-библиотеками:

1. **Деманглинг**: `ffi.demangle("_Z3fooi")` → `"foo(int)"`. Прогоняет
   12 имён: функции, методы, `std::cout`, операторы new/delete,
   шаблонный `std::vector<int>::end()`, конструктор `std::string`,
   не-mangled имена (`puts`) и заведомо невалидное (`_Zbad`).
2. **Загрузка C++-библиотеки**: `ffi.load_cxx("libstdc++.so.6")` и поиск
   символов по mangled-именам (`_ZSt4cout`, `_ZdlPv`).

C++-компилятор «кодирует» имена функций с пространствами имён и типами
аргументов (name mangling, Itanium C++ ABI). Чтобы вызвать такую функцию
через FFI, нужно знать её mangled-имя — demangle помогает его читать.

## 2. Как запустить

```bash
./lolli examples/ffi_cxx.lolli
```

Реальный вывод:

```text
=== Деманглинг символов C++ ===

   _Z3fooi -> foo(int)
   _ZN3foo3barEv -> foo::bar()
   _ZSt4cout -> std::cout
   _ZNK5Point5x_implEv -> (invalid)
   _ZNSt6vectorIiSaIiEE3endEv -> std::vector<int, std::allocator<int> >::end()
   _ZdlPv -> operator delete(void*)
   _Znwm -> operator new(unsigned long)
   _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEC1Ev -> std::__cxx11::basic_string<char, …>::basic_string()
   _ZNSolsEi -> std::ostream::operator<<(int)
   puts -> puts
   strlen -> strlen
   _Zbad -> (invalid)

=== Загрузка C++-библиотеки ===

libstdc++.so.6 handle: ptr(0x56117bd0c740)
std::cout symbol:       ptr(0x7fad91bfd500)
operator delete(void*): ptr(0x7fad91a8d8d0)
```

💡 Почему `_ZNK5Point5x_implEv` невалиден? В mangled-имени длина каждой
части записана числом: `5x_impl` означает «5 символов», но `x_impl` —
это 6 символов. Правильно было бы `_ZNK5Point6x_implEv`. Деманглер
справедливо отвергает имя — хороший урок внимательности.

## 3. Как устроен

```text
строки 3–17    список имён: валидные, не-mangled, невалидные
строки 19–26   for + demangle → печать (null → «(invalid)»)
строки 28–30   ffi.load_cxx("libstdc++.so.6")
строки 32–35   ffi.sym по mangled-именам → указатели
```

## 4. Что за что отвечает в коде

| Строки | Код | За что отвечает |
|---|---|---|
| 4–16 | `let names = […]` | Подборка реальных mangled-имён из Itanium ABI: `_Z` — префикс, `3foo` — имя длины 3, `i` — int-аргумент, `N…E` — вложенные имена (namespace/class), `K` — const-метод, `St` — std::, `I…E` — шаблонные аргументы. |
| 20 | `ffi.demangle(name)` | Нативная обёртка над `abi::__cxa_demangle` из libstdc++. Не-mangled имена возвращаются как есть; невалидные → `null`. |
| 21–25 | `if d == null … else …` | Ветка для невалидных имён — пример не падает на `_Zbad`. |
| 29 | `ffi.load_cxx("libstdc++.so.6")` | Как `ffi.load`, но гарантированно подтягивает C++-рантайм (нужен для demangle и C++-библиотек). |
| 32–35 | `ffi.sym(libstdcxx, "_ZSt4cout")` | Поиск символа **по mangled-имени**: `std::cout` — это объект, а не функция; указатель на него можно получить, но работать с ним через FFI нужно осторожно (это C++-объект со своим layout). |

### Шпаргалка по чтению mangled-имён

| Фрагмент | Значение |
|---|---|
| `_Z` | префикс Itanium ABI |
| `3foo` | идентификатор `foo` (длина 3) |
| `N3foo3barE` | `foo::bar` (nested) |
| `K` | const-метод |
| `St` | `std::` |
| `IiSaIiEE` | шаблонные аргументы `<int, allocator<int>>` |
| `v` / `i` / `d` / `Pv` | void / int / double / void* |
| `C1` / `D1` | конструктор / деструктор |
| `dl` / `nw` | operator delete / operator new |

## 5. Ключевые понятия

- [`ffi.demangle` / `ffi.load_cxx`](../../library.md#модуль-ffi).
- [ffi_test](ffi_test.md) — базовая механика вызова.
- [ffi_struct](ffi_struct.md) — layout объектов (пригодится для C++-объектов без виртуальных методов).

## 6. Упражнения

1. Скомпилируйте свою C++-библиотеку (`g++ -shared -fPIC`) с `extern "C"`-обёрткой и вызовите её через `ffi.call` — extern "C" отключает mangling.
2. Узнайте mangled-имя своей функции: `nm -D lib.so | grep имя`, затем demangle его.
3. Исправьте `_ZNK5Point5x_implEv` на `_ZNK5Point6x_implEv` — demangle сработает.
4. Вызовите `operator new(size_t)` (`_Znwm`) через FFI и освободите память `operator delete` (`_ZdlPv`).

## 7. Подводные камни

- Вызов C++-методов напрямую сложен: скрытый аргумент `this`, виртуальные
  таблицы, исключения. Для продакшена пишите `extern "C"`-обёртки.
- C++-исключения, вылетевшие через FFI, не ловятся `try/catch` LoLLI —
  процесс завершится (std::terminate).
- `ffi.sym` по имени объекта (`std::cout`) даёт адрес данных, а не функции —
  `ffi.call` по нему упадёт.
- Деманглер требует libstdc++; на системах без неё `load_cxx` бросит ошибку.
