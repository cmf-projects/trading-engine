# EST-10. Evaluator и журналы IV/RV

[Порядок работы и сборка](../tickets.md) · [План](../plan.md), шаг 1 · Реализация

**Вход** — [EST-07](EST-07.md), [EST-08](EST-08.md), [EST-09](EST-09.md).
**Основание** — [ТЗ](../requirements.md), § 1.3–1.6, 2, 3 · [D004](../decisions.md#d004-сравнение-по-условиям-применения) · [D007](../decisions.md#d007-обновление-движком-и-прогноз-по-запросу) · [D008](../decisions.md#d008-два-начала-прогноза) · [D009](../decisions.md#d009-свежесть-данных-для-модели-и-потребителя) · [D010](../decisions.md#d010-обработка-разрывов-по-модели) · [D012](../decisions.md#d012-обучение-адаптация-и-оценка) · [Сценарии приёмки](../validation.md).

## Задача

Вынеси расписание запросов и проверку прогнозов в Evaluator. Вызывай Forecast по умолчанию через константный интерфейс. Раздели выдачу, появление факта и оценку ошибки. Сохрани ключи сопоставления из §3, времена запроса и наблюдения, origin, target, возраст котировок, отказы модели и потребителя, ссылку на факт и его доступность во времени. Передай небольшой образец дампа EST-12 и EST-18.

## Границы изменений

- [`src/estimator/journal.cc`](../../../src/estimator/journal.cc)
- [`src/estimator/journal.hpp`](../../../src/estimator/journal.hpp)
- [`src/estimator/rv_journal.cc`](../../../src/estimator/rv_journal.cc)
- [`src/estimator/rv_journal.hpp`](../../../src/estimator/rv_journal.hpp)
- [`src/estimator/journal_io.hpp`](../../../src/estimator/journal_io.hpp)
- [`tests/estimator_journal_test.cc`](../../../tests/estimator_journal_test.cc)

Для чтения

- [`src/app/estimator_feed.cc`](../../../src/app/estimator_feed.cc)
- [`scripts/estimator_report.py`](../../../scripts/estimator_report.py)
- [`scripts/rv_report.py`](../../../scripts/rv_report.py)

## Приёмка

Один Observe на вход, несколько запросов не меняют состояние. Повтор одного ключа не дублирует итог. У IV факт виден к цели с учётом свежести, повтор из 6.5 различим. У RV нужны все шаги в пределах сессии и срока контракта, при пропуске получаем gap_in_target даже после Hold. На конце ленты незавершённые цели без ошибки. Сверены исходные прогнозы и совместимость читателей.

После сборки выполни как минимум следующие проверки из корня проекта.

```sh
ctest --test-dir build-est-10 -R '^(estimator_journal|estimator_feed|estimator_report|rv_report|rv_fit)$' --output-on-failure
```

Сверь список запущенных тестов с фильтром. Прогони также новые тесты тикета. Передай команды, результаты и ограничения по шаблону из каталога.
