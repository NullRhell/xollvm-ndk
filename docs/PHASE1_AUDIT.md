# Auditoria técnica — branch Archaic

**Repositório:** YanRhell/xollvm-ndk  
**Branch:** Archaic  
**Base inicial:** ea5643777f4c99a18a75b2994768dd95aa18586d  
**Escopo:** revisão dirigida da tabela de ponteiros, pipeline/ordenação, split básico, seleção individual, Function Partitioning e documentação.

> Esta é uma auditoria de código e dos testes automatizados disponíveis. Não é uma certificação formal nem prova de compatibilidade com todas as ABIs ou de resistência absoluta à engenharia reversa.

## Resumo

A branch anterior já tinha introduzido um protocolo atômico para inicialização de EncryptedPtrTable, seleção por -obf-include e perfis baseados em métricas. A branch Archaic acrescenta Function Partitioning real via CodeExtractor e corrige o tratamento de ciclos na ordenação do pipeline.

## Achados e correções

### Corrigido — ciclos silenciosos na ordenação

**Arquivo:** ObfuscationPipeline.cpp

A ordenação topológica antiga acrescentava os nós restantes alfabeticamente quando as dependências formavam um ciclo. Isso ocultava uma configuração contraditória e permitia uma ordem que não respeitava as regras declaradas.

**Correção:** agora o pipeline identifica os nós restantes e chama report_fatal_error com os nomes envolvidos. Não há fallback silencioso.

**Pendente:** teste unitário específico para a mensagem do ciclo.

### Corrigido — diagnóstico incorreto do split

**Arquivo:** SplitBasicBlock.cpp

Uma mensagem de configuração inválida identificava o pass como BCF e o texto do limite de num não correspondia ao intervalo aceito.

**Correção:** mensagens alinhadas ao nome split e ao intervalo 2 <= num <= 10.

### Implementado — Function Partitioning individual

**Arquivos:** FunctionPartitioning.cpp, include/llvm/Transforms/Obfuscator/FunctionPartitioning.h, ObfuscationConfig.cpp, ObfuscationPipeline.cpp e PassIds.h.

O novo pass fpart usa o CodeExtractor do LLVM para mover um loop natural elegível para uma função auxiliar. A configuração é resolvida para cada função de origem; pode ser usada por anotação ou por obf-default junto com obf-include.

O pass atual:
- extrai no máximo um loop por função;
- prioriza loops internos e menores;
- exige preheader e latch;
- aplica limites de blocos e instruções;
- rejeita regiões de EH, varargs, alloca, musttail, invoke, callbr, indirectbr, chamadas returns_twice e intrinsics de corrotina/GC;
- marca a função auxiliar como noinline.

**Limitação:** não é um particionador de regiões arbitrárias. EH, varargs, alloca dentro do loop e outras construções complexas continuam fora do escopo.

### Corrigido — documentação desalinhada

Os READMEs foram reorganizados em português brasileiro e os guias de build/perfis foram alinhados à referência LLVM 21.1.8 / NDK r30. Foram removidas referências incorretas a repositório privado e instruções antigas de LLVM 22/23.

## Revisão da EncryptedPtrTable

A implementação herdada da branch anterior usa um estado atômico por tabela:
- 0: ainda não inicializada;
- 1: uma thread iniciou a inicialização;
- 2: inicialização publicada como concluída.

O protocolo usa leitura acquire, compare-exchange para adquirir a inicialização e publicação release depois de preencher as entradas. Os slots voláteis continuam com papel anti-folding; não são tratados como mecanismo de sincronização.

**Ainda falta:** stress test multithread em runtime, TSAN quando suportado, validação do caminho de falha/terminação e testes em targets reais. Um gate estrutural de IR não substitui esses testes.

## Evidências de CI

- Run #21: build do plugin LLVM 21.1.8 e smoke test do allow-list exato -obf-include concluídos com sucesso.
- Run #22: workflow validate-harness.yml concluído como success no commit ea5643777f4c99a18a75b2994768dd95aa18586d.
- [Run #23](https://github.com/YanRhell/xollvm-ndk/actions/runs/50506889390): build do plugin LLVM 21.1.8, smoke test do -obf-include e validações Python concluídos com sucesso no commit a9eb888b6d73dda0029d25c0c19d0687737489b0.
- [Run #24](https://github.com/YanRhell/xollvm-ndk/actions/runs/50507129258): build LLVM 21.1.8 e smoke test estrutural do Function Partitioning concluídos com sucesso.
- [Run #29](https://github.com/YanRhell/xollvm-ndk/actions/runs/50507500888): build e teste do fpart concluídos com sucesso; o workflow compilou os executáveis original e transformado e comparou suas saídas.
- [Run #30](https://github.com/YanRhell/xollvm-ndk/actions/runs/50507623786): validação da versão mais recente do fpart, incluindo os filtros returns_twice/corrotina/GC, concluída com sucesso. Os dois jobs passaram e o passo de smoke test do fpart terminou como success.

Os runs #29 e #30 validam o caso de teste de runtime incluído no workflow, mas não substituem testes diferenciais mais amplos, sanitizers, testes Android/NDK em todas as ABIs ou benchmarks.

## Pendências de auditoria

1. Compilar o novo pass no LLVM 21.1.8 e corrigir incompatibilidades com CodeExtractor/API.
2. Adicionar testes diferenciais de runtime para loops com múltiplas saídas, PHIs, chamadas e valores de saída.
3. Adicionar casos para EH, varargs, corrotinas, atomics, loops aninhados e endereços de blocos.
4. Executar TSAN, ASan e UBSan quando o ambiente permitir.
5. Testar Windows/NDK r30 e as ABIs Android usadas pelos aplicativos.
6. Medir tempo de compilação, tamanho de .text, overhead em runtime e custo dos helpers.
7. Revisar icall, indgv, VM e o motor de verificação com testes específicos.
8. Adicionar teste direto para ciclos inválidos na ordenação do pipeline.

## Critério para encerrar

Um item só deve ser marcado como validado depois de compilar no LLVM declarado e passar pelo teste relevante. Build do plugin, verificação de IR, teste diferencial de runtime, sanitizer e benchmark são evidências distintas e devem ser registradas separadamente.
