# Auditoria de outros projetos OLLVM

Data: 2026-12-19  
Branch auditada: `Archaic`  
Alvo do projeto: LLVM 21.1.8 / Android NDK r30 / AArch64.

## Resumo

Foram revisados os projetos OLLVM clássico, Hikari, Pluto, Polaris, O-MVLL e o xollvm moderno de und3ath. A conclusão é que Archaic já incorpora boa parte das técnicas clássicas e várias ideias de arquitetura modernas. As lacunas mais interessantes estão no backend/MIR, anti-hooking configurável e transformação de acesso a estruturas. Nenhuma dessas deve ser copiada sem uma implementação específica para LLVM 21 e validação de ABI/Android.

## Comparativo

| Projeto / técnica | Situação no Archaic | Decisão |
|---|---|---|
| OLLVM clássico: BCF, split, substitution, flattening | Cobertos por `bcf`, `split`, `substitution`, `flattening`. | Não duplicar passes. |
| Hikari: FunctionWrapper, IndirectBranching, StringEncryption | Cobertos por `fw`, `indbr`, `strenc`. | Manter versões Archaic; não copiar código legado. |
| Pluto / Polaris: MBA | `mba` já existe, com configuração e controles próprios. | Comparar expressividade/qualidade, não adicionar um alias sem ganho mensurável. |
| Polaris: Alias Access | Cobertura parcial: flattening já tem opções de indireção/alias do estado do dispatcher; não há pass genérico de alias access para variáveis locais. | Candidato de pesquisa; precisa limitar a casos sem escape/volatile/atomic/aliasing complexo. |
| Polaris: Linear MBA | `mba` existe, mas equivalência exata com o algoritmo Linear MBA do Polaris não foi confirmada nesta revisão. | Fazer análise de algoritmo antes de integrar; não declarar compatibilidade. |
| Polaris: Globals Encryption | Coberto parcialmente por `strenc` para strings e `constenc` para constantes numéricas; não equivale necessariamente à criptografia geral de globais mutáveis. | Não criptografar globais mutáveis sem análise de inicialização, TLS, relocations e concorrência. |
| Polaris: MIR/backend obfuscation | Não existe pass equivalente no Archaic atual. Polaris atua também no Machine IR e descreve dirty-byte insertion, function splitting, junk instructions e substitution. | Principal lacuna de pesquisa; exige backend AArch64 próprio, análise de MC/relocations/unwind/debug e forte suíte de validação. Não portar código LLVM 16 diretamente. |
| Pluto/Polaris: Enhanced Flattening / Random Control Flow | `flattening` e `bcf` já cobrem a família clássica; algoritmo enhanced/random específico não foi confirmado como equivalente. | Possível evolução futura, primeiro comparar algoritmo e overhead. |
| Pluto: Variable Substitution | Não há pass com esse nome identificado; `substitution` e `mba` não são automaticamente equivalentes. | Candidato futuro, desde que preservadas semântica de tipos, overflow e flags LLVM. |
| Pluto: Trap Angr | Não há equivalente identificado. | Não portar sem análise de falso positivo, suporte AArch64 e impacto em execução/debug. |
| O-MVLL: Python policy API | Archaic usa anotações `obf:`, aliases, defaults e configuração por função; não oferece API Python de callbacks no mesmo formato. | A API Python pode ser um frontend futuro, mas não é um pass novo e aumenta dependências/complexidade. |
| O-MVLL: anti-hooking | Não há pass dedicado com esse nome. | Candidato de alto risco; requer definição clara de threat model, arquitetura e compatibilidade com Frida/PLT/GOT, sem quebrar instrumentação legítima. |
| O-MVLL: struct access obfuscation | Não há callback/pass genérico equivalente identificado. | Candidato futuro restrito a structs elegíveis; evitar layouts ABI públicos, JNI tables, atomics, volatile e structs compartilhadas. |
| xollvm moderno: deterministic seeding / seed manifest | Já existe no Archaic. | Não duplicar. |
| xollvm moderno: IR budget / gates / runtime test harness | Já existe no Archaic, incluindo métricas JSONL e runner. | Não duplicar; ampliar cobertura de validação. |
| xollvm moderno: config dump / metrics | Já existem `obf-dump-config` e `obf-metrics`. | Não duplicar. |
| xollvm moderno: JSON reports / CFG snapshots / HTML viewer | Não confirmado como conjunto equivalente completo no Archaic nesta revisão. | Melhor melhoria de engenharia: relatório de transformações por função/pass e snapshots reproduzíveis. |

## Recomendações por prioridade

### Prioridade 1 — baixo risco e alto retorno

1. Completar relatório de transformações por função/pass: pass aplicado, quantidade de sites alterados, motivos de skip e crescimento de IR.
2. Expor snapshots/diffs de CFG por pass no runner, sem alterar o comportamento do compilador.
3. Adicionar testes diferenciais para `-O0`, `-O2`, LTO, PIC e AArch64; medir tamanho, tempo e overhead.

Parte da infraestrutura já existe (`obf-metrics`, seed manifest, IR gates e runtime runner), portanto a evolução deve reutilizar essa base.

### Prioridade 2 — pesquisa e protótipo isolado

1. Alias Access para variáveis locais elegíveis.
2. Variable Substitution com regras formais para tipos inteiros/flags de overflow.
3. Nova variante de flattening/RCF comparada contra a implementação atual por métricas e testes diferenciais.

Cada protótipo deve ter opção individual por função, default desligado e budget de crescimento.

### Prioridade 3 — backend AArch64 e runtime

1. MIR/backend obfuscation inspirada em Polaris.
2. Anti-hooking configurável inspirado em O-MVLL.
3. Struct access obfuscation restrita a layouts internos e não ABI.

Esses recursos não devem ser misturados no pipeline IR como se fossem simples passes comuns. Eles exigem pontos de extensão específicos e validação de relocations, unwind, CFI, PAC/BTI quando aplicável, linker e runtime Android.

## Não portar diretamente

- Código de Pluto (LLVM 14), Polaris (LLVM 16), Hikari (LLVM 6–8) ou OLLVM clássico (LLVM 3–4) sem adaptação de APIs e revisão de semântica.
- Dirty bytes/junk assembly sem controle preciso de disassembly, relocations, unwind e execução em AArch64.
- Anti-hooking ou anti-debug genérico sem threat model e testes que provem que não quebra ferramentas de instrumentação/diagnóstico legítimas.
- Transformações de memória que alterem layout de structs públicas, JNI, atomics, TLS ou objetos com aliasing complexo.

## Referências consultadas

- OLLVM clássico: https://github.com/obfuscator-llvm/obfuscator
- Hikari (arquivado): https://github.com/HikariObfuscator/Hikari
- Pluto: https://github.com/bluesadi/Pluto
- Polaris: https://github.com/za233/Polaris-Obfuscator
- O-MVLL: https://github.com/open-obfuscator/o-mvll
- O-MVLL docs: https://obfuscator.re/omvll/
- xollvm moderno: https://github.com/und3ath/xollvm
- Catálogo comunitário OLLVM: https://github.com/lich4/awesome-ollvm

## Limites desta auditoria

Esta é uma auditoria de capacidades documentadas e da arquitetura/fonte consultada; não é uma validação experimental dos algoritmos de terceiros. Nenhuma GitHub Action, CI ou build foi executada. A próxima etapa de implementação deve começar com protótipos isolados e testes de semântica/performance no LLVM 21.1.8 / NDK r30 / AArch64.
