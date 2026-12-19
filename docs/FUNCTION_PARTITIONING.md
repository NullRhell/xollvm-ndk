# Function Partitioning (fpart)

O passe fpart implementa particionamento real de função: seleciona um loop natural e usa o CodeExtractor do LLVM para movê-lo para uma função auxiliar. Isso é diferente de split, que divide blocos básicos dentro da mesma função.

## 1. Configuração individual

A configuração é resolvida na política da função que está sendo processada. Funções distintas podem usar limites diferentes:

~~~cpp
#define OBF(spec) __attribute__((annotate("obf: " spec)))

OBF("fpart(minBlocks=2,minInsts=8,maxBlocks=16,maxInsts=128)")
int rotina_a(int n) {
    int s = 0;
    for (int i = 0; i < n; ++i)
        s += i * 3;
    return s;
}

OBF("fpart(minBlocks=3,minInsts=20,maxBlocks=32,maxInsts=256)")
int rotina_b(int n) {
    int s = 1;
    for (int i = 0; i < n; ++i)
        s = (s ^ i) + (i * 7);
    return s;
}
~~~

Também pode ser aplicado somente às funções selecionadas:

~~~text
-obf-default=fpart(minBlocks=2,minInsts=8,maxBlocks=24,maxInsts=180)
-obf-include=nome_exato_1,nome_exato_2
~~~

O filtro -obf-include compara nomes de ligação exatos e limita apenas -obf-default. Anotações explícitas seguem as regras normais de resolução.

## 2. Parâmetros

| Parâmetro | Padrão | Limite | Significado |
|---|---:|---:|---|
| minBlocks | 2 | 2–256 | Número mínimo de blocos básicos no loop. |
| maxBlocks | 32 | minBlocks–256 | Número máximo de blocos básicos. |
| minInsts | 8 | 1–100000 | Número mínimo de instruções na região. |
| maxInsts | 256 | minInsts–100000 | Número máximo de instruções. |

No máximo **um loop** é extraído por função em cada execução do pass. A seleção prioriza loops mais internos; em caso de empate, escolhe o menor e usa o nome do bloco de cabeçalho como critério determinístico.

## 3. Como funciona

1. Obtém LoopInfo e DominatorTree da função.
2. Enumera loops naturais, começando pelos internos.
3. Exige preheader e latch únicos.
4. Aplica os limites de blocos e instruções.
5. Rejeita construções que ainda não fazem parte da matriz segura.
6. Consulta CodeExtractor::isEligible().
7. Extrai a região para uma função auxiliar com sufixo .fpart.
8. Marca o helper como noinline e invalida as análises da função alterada.

O CodeExtractor calcula inputs/outputs, cria a chamada no corpo original e atualiza o fluxo de controle e PHIs.

## 4. Exclusões atuais

A primeira implementação prefere não transformar a arriscar alteração semântica. Ela ignora:
- funções variádicas, naked e returns_twice; chamadas returns_twice, intrinsics de corrotina/GC e localescape/localrecover;
- regiões de exception handling;
- blocos com endereço tomado;
- alloca dentro do loop;
- invoke, callbr, indirectbr e resume;
- musttail;
- loops sem preheader ou latch;
- loops fora dos limites configurados.

O próprio CodeExtractor pode rejeitar regiões adicionais por critérios de SSA, dominância, entradas ou saídas.

## 5. Posição no pipeline

fpart roda depois de transformações locais como mba, substitution, split e sdiff, e antes de transformações agressivas do CFG, como bcf, flattening, indbr, icall, indgv e vm.

A extração altera o módulo e o corpo da função. Por isso, o pass invalida as análises da função. Com -obf-verify, o pipeline verifica o IR após os passes e ao final do módulo.

A função auxiliar é uma nova função. Não presuma que uma função criada durante a transformação receba automaticamente todos os mesmos passes subsequentes; confira o IR final e a configuração escolhida.

## 6. Teste manual

~~~bash
clang-21 -O0 -emit-llvm -S fpart.c -o fpart.ll
opt-21 -load-pass-plugin=./build/Obfuscator.so \
  -passes=obfuscation -obf-verify \
  -S fpart.ll -o fpart.obf.ll
grep -n 'nome_da_funcao.fpart' fpart.obf.ll
opt-21 -passes=verify fpart.obf.ll -disable-output
~~~

A ausência do helper indica que nenhum loop passou pelos critérios ou que o pass não foi ativado para a função. Use -obf-verbose para registrar decisões do pass.

## 7. Estado e evolução

O suporte atual é loop outlining conservador, não um particionador universal. Para ampliar a cobertura, primeiro adicione testes para múltiplas saídas, PHIs complexas, chamadas, atomics, corrotinas e EH. Depois relaxe as exclusões individualmente. Não remova as barreiras de elegibilidade apenas para aumentar o número de helpers.
