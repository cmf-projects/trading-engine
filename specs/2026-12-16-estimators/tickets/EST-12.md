# EST-12. Изолированные слоты в listen

[Порядок работы и сборка](../tickets.md) · [План](../plan.md), шаг 2 · Реализация

**Вход** — [EST-10](EST-10.md), [EST-11](EST-11.md).
**Основание** — [ТЗ](../requirements.md), § 1.2–1.5, 2 · [D001](../decisions.md#d001-исследование-качества-прогноза) · [D003](../decisions.md#d003-один-эстиматор-или-ансамбль-на-слот) · [D006](../decisions.md#d006-данные-по-запросу-модели) · [D007](../decisions.md#d007-обновление-движком-и-прогноз-по-запросу) · [D010](../decisions.md#d010-обработка-разрывов-по-модели) · [D012](../decisions.md#d012-обучение-адаптация-и-оценка) · [Сценарии приёмки](../validation.md).

## Задача

Соедини проверенные настройки, фабрики и Evaluator для run.task = "estimator". Веди состояние по слоту, модели и объекту. Передавай наблюдения и разрывы один раз. Сохраняй manifest.json, instruments.tsv, observations.tsv, forecasts.tsv и scores.tsv под dump/<population_id>/<slot_id>/estimator/ с параметрами и происхождением обучения.

## Границы изменений

- [`src/app/run.cc`](../../../src/app/run.cc)
- [`src/app/estimator_feed.cc`](../../../src/app/estimator_feed.cc)
- [`src/app/estimator_feed.hpp`](../../../src/app/estimator_feed.hpp)
- [`src/app/session_dump.cc`](../../../src/app/session_dump.cc)
- [`tests/estimator_feed_test.cc`](../../../tests/estimator_feed_test.cc)

Для чтения

- [`cmd/listen/main.cc`](../../../cmd/listen/main.cc)
- [`src/config/population.cc`](../../../src/config/population.cc)
- [`src/estimator/journal.cc`](../../../src/estimator/journal.cc)
- [`src/estimator/rv_journal.cc`](../../../src/estimator/rv_journal.cc)

## Приёмка

Один и два слота получают общую ленту с положенной видимостью. Разные контракты и слоты не влияют друг на друга. В исследовании нет заявок и исполнений. Сопутствующий журнал в режиме стратегии работает, торговые решения сохранены. Передай воспроизводимую конфигурацию EST-13.

После сборки выполни как минимум следующие проверки из корня проекта.

```sh
ctest --test-dir build-est-12 -R '^(estimator_feed|estimator_journal|multi_feed|feed_exit|config)$' --output-on-failure
```

Сверь список запущенных тестов с фильтром. Прогони также новые тесты тикета. Передай команды, результаты и ограничения по шаблону из каталога.
