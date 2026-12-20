# Auditoria e plano de integração: O-MVLL + Polaris

Data: 2026-12-19  
Branch: `Archaic`  
Alvo: LLVM 21.1.8 / Android NDK r30 / AArch64.

## Decisão executiva

A integração será seletiva. O Archaic já possui um conjunto grande de passes próprios; importar um pass com nome diferente que faz a mesma coisa aumentaria manutenção sem melhorar a proteção. O critério é substituir somente quando houver ganho técnico demonstrável, adicionar recursos realmente ausentes e manter cada transformação desligada por padrão até passar por testes de semântica, ABI e performance.

## Matriz O-MVLL

| Recurso documentado no O-MVLL | Situação no Archaic | Decisão |
|---|---|---|
| String encoding: global/local/stack/replace | `strenc` usa ChaCha20 tableless por padrão, AES-128-CTR e XOR legado; gera chave por módulo, mascara a chave ChaCha no binário e usa buffers locais ou ctor para strings persistentes. A seleção agora reconhece diretivas printf reais em vez de pular qualquer string com `%`. | Manter ChaCha20 como padrão. Não há ganho comprovado em trocar por outra cifra sem mudar o modelo de chave; a chave e o decryptor continuam no binário. Avaliar separadamente key derivation externa e redução de exposição em runtime. |
| Control-flow flattening | `flattening` existe. | Manter; comparar robustez e compatibilidade EH/PHI antes de qualquer troca. |
| Break control flow / opaque predicates | `bcf` existe. | Manter; adicionar somente variantes com prova de equivalência e limites de crescimento. |
| Arithmetic obfuscation | `mba` e `substitution` existem. | Melhorar seleção de padrões/rodadas; não criar alias redundante. |
| Opaque constants | `constenc` existe. | Manter e comparar políticas de seleção/exclusão. |
| Indirect branch / indirect call | `indbr` / `icall` existem; `vcall` também existe. `icall` oferece resolver por função ou tabela de ponteiros codificados; `adec.callTrampoline` adiciona slot volátil local. | Manter. Não há evidência de que um terceiro pass de indirect call supere esses modos. Comparar resolver vs table por binário e benchmark, sem mascarar imports Android. |
| Basic-block split | `split` existe. | Manter; expandir cobertura de EH/PHI e testes de casos-limite. |
| Basic-block duplicate | `bbdup` foi adicionado com seleção por predecessor, clone de bloco puro e atualização explícita dos PHIs sucessores. | Escopo inicial restrito a blocos sem PHIs próprios, sem self-loop, com branch direto, operações inteiras puras e loads inteiros simples; não é um port integral do Polaris. |
| Function outline | `fpart` extrai loops naturais; `foutline` agora extrai blocos básicos não-entry com branch incondicional/return em helpers, com restrições de scalar-only e aceita apenas ponteiros para allocas estáticas do entry block; sem PHIs, allocas locais à região, EH ou intrinsics sensíveis ao stack. | Variante conservadora inspirada no O-MVLL FunctionOutline, usando LLVM CodeExtractor. Não é port literal; fixture de runtime/IR adicionada, build e O2/NDK validation pendentes. |
| Struct access obfuscation | `structaccess` foi implementado para GEPs diretos `{0, field}` constantes, `inbounds`, address space 0. | Primeira versão usa offsets do `DataLayout` sem alterar layout/ABI; GEPs dinâmicos/aninhados e address spaces especiais são ignorados. |
| Variable access obfuscation | `indgv` trata referências a globais, mas não é equivalente a variável local/field access. | Candidato de adição com escopo restrito; excluir volatile, atomic, TLS, addrspace especial, escape/aliasing desconhecido e objetos ABI. |
| Shuffle operations | `shuffle` foi implementado como pass independente para troca adjacente de operações inteiras puras e independentes. | Primeira versão conservadora adicionada ao pipeline, com `prob`, `maxSites`, seed determinística e skip reasons. Não move operações através de memória/efeitos colaterais. |
| Anti-hooking | Não existe pass dedicado equivalente. | Não portar como mecanismo de evasão/anti-instrumentação. Priorizar hardening verificável e compatível com ferramentas de diagnóstico e segurança. |
| Python policy API | Archaic usa CLI, perfis e anotações `obf:`. | Não adicionar CPython como dependência obrigatória. Se necessário, criar frontend externo que gere anotações/perfis, sem runtime Python no compilador. |
| Report diff | Archaic já tem métricas/relatórios e harness, mas a equivalência com diff de pseudocódigo do O-MVLL não foi validada. | Melhorar relatórios de IR/CFG e contagem de sites; não depender de saída de decompilador. |
| Inline JNI / ObjC cleaner / logger bind | Recursos específicos de integração/runtime e não equivalentes a um pass genérico de proteção C/C++ Android. | Não importar para o núcleo. Avaliar separadamente apenas se houver requisito real de produto. |

## Matriz Polaris

| Recurso documentado | Situação no Archaic | Decisão |
|---|---|---|
| Alias Access (ponteiros aliases para locais) | `aliasaccess` foi adicionado: um slot de ponteiro local por alloca elegível, com loads/stores redirecionados. | Primeira versão é deliberadamente de um nível; não replica a rede multi-nível do Polaris. Ignora ponteiros escapados, GEPs, lifetime, volatile/atomic e allocas dinâmicas. |
| Flattening / indirect branch / indirect call / string encryption / BCF / substitution / function merge | Já existem equivalentes Archaic. | Não substituir por código LLVM 16; comparar algoritmos em testes isolados antes de considerar melhorias. |
| Linear MBA | `mba(strategy=linear)` foi integrado ao pass existente: seleciona identidades algébricas exatas para AND/OR/XOR, sem ruído runtime. | Reuso dos três formatos de identidade já presentes no `MbaUtils`; não é port literal do código LLVM 16 do Polaris. Regressão de IR/runtime adicionada; build e O2 gate pendentes. |
| Dirty Bytes Insertion (MIR) | Não existe. | Não importar assembly/bytes inválidos de forma direta. Qualquer experimento precisa ser um pass MachineFunction AArch64 isolado e preservar fluxo de execução, relocations, unwind, CFI e BTI/PAC. |
| Function Splitting (MIR) | Não existe. `fpart` atua no IR e não é equivalente. | Projeto separado no backend; não simular com IR pass. |
| Junk Instruction Insertion (MIR) | Não existe. | Não adicionar instruções com efeitos colaterais artificiais que possam alterar estado arquitetural, flags, memória ou exceções. Só considerar sequências semanticamente neutras e verificadas. |
| Instruction Substitution (MIR) | `substitution` atua no IR; não equivale a MIR substitution. | Possível extensão futura de backend, com tabelas por subtarget e validação MC/MI. |


## Revisão adicional: strings, indirect calls e anti-decompiler

### String encryption
- `cipher=chacha` já é o padrão: ChaCha20 tableless evita as tabelas AES no binário; AES-128-CTR permanece disponível e XOR é apenas legado.
- A chave ChaCha é mascarada no global e reconstruída em runtime por função; isso aumenta o custo de recuperação estática, mas não é um segredo externo. Um analista que controle o processo pode observar a chave ou o texto no ponto de uso.
- O nonce de ChaCha20 é derivado de índice e conteúdo e inclui o índice no campo de 96 bits; dentro do limite do índice de módulo, os valores por string são distintos. Não há justificativa técnica atual para substituir por XChaCha20 apenas por nome/maior nonce.
- A seleção de formato foi refinada: `skipfmt=1` preserva diretivas printf reconhecidas, mas strings comuns com percentuais agora podem ser cifradas. `encfmt=1` continua sendo opt-in e é aplicado ao módulo inteiro.
- Criptografia de strings não substitui segredo externo: a chave de descriptografia acompanha o executável e o plaintext precisa existir em memória quando consumido.

### Indirect call
- `icall(mode=resolver)` obscurece o call site com um resolver e IDs, mas os destinos continuam presentes como referências de função no switch.
- `icall(mode=table)` codifica os ponteiros na tabela e os decodifica no call site; isso altera o padrão estático, mas não elimina os destinos nem impede análise dinâmica.
- `adec.callTrampoline` usa slot volátil na stack e é menos expressivo; não é uma melhoria clara sobre `icall`.
- `vcall` acrescenta dispatch e decoys, mas tem maior custo. Não foi criado um novo modo redundante; medir resolver/table/vcall no mesmo fixture é a próxima etapa.

### Anti-decompiler AArch64
- O ADec já tem backend AArch64 com gadgets de dados de 4 bytes saltados por branch, além de opaque decoys, indirect branch, call trampoline e alias confusion.
- Como AArch64 usa instruções de tamanho fixo, não há sobreposição de instruções como em x86; os gadgets confundem recuperação de CFG/dados, mas não impedem desassemblagem.
- Gadgets usam inline assembly com side effects para evitar remoção pelo otimizador. Manter opt-in e validar com assembler, linker, BTI/PAC e unwind em builds AArch64 reais.
- Não portar junk bytes arbitrários nem instruções privilegiadas/indefinidas: podem causar falha de build ou execução.

## O que deve ser mantido e o que deve mudar

### Manter
- `strenc`, `constenc`, `mba`, `substitution`, `bcf`, `split`, `flattening`.
- `icall`, `vcall`, `indbr`, `indgv`, `fw`.
- `fpart` como particionamento específico de loops.
- Pipeline, métricas, seed manifest, IR budget, gates e runtime harness existentes.

### Adicionar em camadas

1. **IR / baixo risco:** `shuffle` e a primeira versão restrita de `bbdup` foram implementados; a validação runtime/LLVM ainda está pendente.
2. **IR / médio risco:** `structaccess` e a primeira versão de `aliasaccess` foram implementados em escopo restrito; opaque variable access continua pendente.
3. **IR / médio-alto risco:** `foutline` já implementa outlining conservador de blocos básicos, separado de `fpart`; expandir cobertura só com testes para outputs múltiplos, pointer/alloca e EH.
4. **MBA:** estratégia Linear MBA opcional dentro de `mba`, não um pass concorrente.
5. **MIR AArch64:** projeto independente para function splitting e substitution; dirty bytes/junk ficam bloqueados até existir prova de segurança de execução e compatibilidade com ferramentas.
6. **Ferramentas:** relatório por função/pass com sites alterados, skips e motivo, delta de IR/CFG e tempo; frontend Python opcional externo, sem dependência no clang.

## Regras de segurança semântica e compatibilidade

Todo recurso novo deve:
- Ser opt-in e configurável por função, com parâmetros globais como defaults.
- Ter probabilidade, limites de sites/blocos/rodadas e budget de crescimento.
- Pular funções com atributos incompatíveis, naked, interrupt, returns-twice, musttail, coroutine, variadic ou ABI especial quando aplicável.
- Preservar debug metadata quando possível e não corromper EH, PHI, dominância, SSA, atomics, volatile, TLS, relocations ou unwind.
- Ter seed determinística e motivo explícito para cada skip.
- Ser testado em LLVM 21.1.8, AArch64 Android, PIC/PIE, LTO e níveis -O0/-O2 antes de ser recomendado para produção.

## Plano de implementação recomendado

**Lote 1:** auditoria de compatibilidade dos passes atuais; melhorar métricas e relatórios; `bbdup` recebeu uma primeira implementação conservadora, ainda pendente de validação runtime/LLVM.  
**Lote 2:** Alias Access e struct access têm primeiras versões conservadoras; opaque variable access continua pendente.  
**Lote 3:** `foutline` conservador e Linear MBA como estratégia selecionável dentro de `mba`; expansão das exclusões depende de testes AArch64/Android.  
**Lote 4:** MIR AArch64 em projeto isolado, sem misturar com o pipeline IR até completar testes de backend.

## Licenças e proveniência

- O-MVLL: Apache-2.0; preservar avisos e revisar dependências/código antes de portar.
- Polaris: revisar a licença presente no snapshot exato antes de copiar qualquer código; o fato de ser público não autoriza remover avisos.
- A análise de recursos documentados não equivale a uma auditoria linha a linha nem valida compatibilidade LLVM 21.

## Referências

- O-MVLL: https://github.com/open-obfuscator/o-mvll
- O-MVLL documentação: https://obfuscator.re/omvll/
- O-MVLL passes/configuração: https://obfuscator.re/omvll/obfuscation/
- Polaris: https://github.com/za233/Polaris-Obfuscator
- Catálogo OLLVM: https://github.com/lich4/awesome-ollvm

## Limitações desta etapa

Esta matriz foi baseada nos recursos e interfaces documentados dos projetos e na inspeção da estrutura atual do Archaic. Os passes `shuffle`, `structaccess`, `aliasaccess` e `bbdup` foram adicionados desde a auditoria inicial; os demais itens classificados como candidatos ainda não estão implementados. A adição do pass não equivale a compatibilidade de build validada. Nenhuma GitHub Action, CI ou build foi executada.
