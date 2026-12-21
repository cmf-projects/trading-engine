# EST-17. Первая модель поверхности

[Порядок работы и сборка](../tickets.md) · [План](../plan.md), шаг 3 · Нужно решение

**Вход** — [EST-16](EST-16.md), [EST-18](EST-18.md).
**Основание** — [ТЗ](../requirements.md), § 1, 2, 3 · [D002](../decisions.md#d002-типизированный-интерфейс-для-трёх-целей) · [D003](../decisions.md#d003-один-эстиматор-или-ансамбль-на-слот) · [D004](../decisions.md#d004-сравнение-по-условиям-применения) · [D005](../decisions.md#d005-виртуальный-интерфейс-и-адаптеры) · [D006](../decisions.md#d006-данные-по-запросу-модели) · [Сценарии приёмки](../validation.md).

**Открытый вопрос.** Сначала согласовать объект, координаты, сроки, сетку, эталон, сопоставление пропусков, метрику и первую модель. Зафиксировать новые файлы модели и отчёта после выбора.

## Задача

Введи собственные типы наблюдения и прогноза поверхности, подключи модель к фабрике, слоту, оценке и отчёту. Сохраняй идентичность базового актива и координат. Подготовь контрольную поверхность, её копию с известным сдвигом и вариант с пропусками узлов.

## Границы изменений

- [`src/estimator/settings.cc`](../../../src/estimator/settings.cc)
- [`src/estimator/settings.hpp`](../../../src/estimator/settings.hpp)
- [`src/app/estimator_feed.cc`](../../../src/app/estimator_feed.cc)
- [`tests/estimator_feed_test.cc`](../../../tests/estimator_feed_test.cc)
- [`scripts/estimator_report.py`](../../../scripts/estimator_report.py)
- [`tests/estimator_report_test.py`](../../../tests/estimator_report_test.py)

Для чтения

- [`tests/config_test.cc`](../../../tests/config_test.cc)

- [`src/estimator/model.hpp`](../../../src/estimator/model.hpp)
- [`src/strategy/gamma_scalping/smile_dynamics.cc`](../../../src/strategy/gamma_scalping/smile_dynamics.cc)

## Приёмка

Типы исключают случайное смешение со скалярной IV и RV. На трёх примерах доступность узлов и метрика совпадают с ручным расчётом. Пустое пересечение показано отдельно. Повторена сверка EST-13. Торговая улыбка не меняется.

После сборки выполни как минимум следующие проверки из корня проекта.

```sh
ctest --test-dir build-est-17 -R '^(config|estimator_feed|multi_feed|estimator_journal|estimator_report)$' --output-on-failure
```

Сверь список запущенных тестов с фильтром. Прогони также новые тесты тикета. Передай команды, результаты и ограничения по шаблону из каталога.
