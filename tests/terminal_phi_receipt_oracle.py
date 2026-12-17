"""Independent shape oracle for the two restricted terminal-PHI fixtures.

This checks emitted receipt semantics, not the LLVM verifier or general SSA.
"""
import copy
import unittest


def require(ok, message):
    if not ok:
        raise AssertionError(message)


def check_terminal_phi_receipt(doc, flag):
    require(type(flag) is bool, 'fixture Boolean required')
    functions = doc['functions']
    fs = {f['name']: f for f in functions}
    require(len(functions) == 2 and set(fs) == {'pick', 'main'}, 'function inventory')
    pick, main = fs['pick'], fs['main']
    require(pick['params'] == ['bool', 'int', 'int'] and pick['ret'] == 'int', 'pick signature')
    require(main['params'] == [] and main['ret'] == 'int', 'main signature')

    blocks = {b['id']: b for b in pick['blocks']}
    require(len(pick['blocks']) == len(blocks) == 3, 'pick block inventory')
    entry = blocks[pick['entry']]
    require(entry['params'] == [] and len(entry['ops']) == 3, 'pick entry shape')
    ids = []
    for i, (op, typ) in enumerate(zip(entry['ops'], pick['params'])):
        require(op['op'] == 'Argument' and op['type'] == typ and op['integer'] == str(i), 'argument binding')
        require(type(op['id']) is int and op['id'] >= 0 and op['id'] not in ids, 'argument identity')
        ids.append(op['id'])
    term = entry['term']
    require(term['op'] == 'branch' and term['condition'] == ids[0], 'branch condition')
    yes, no = term['yes'], term['no']
    require(yes['args'] == no['args'] == [] and {yes['target'], no['target']} == set(blocks) - {pick['entry']}, 'branch edges')
    for edge, expected in ((yes, ids[1]), (no, ids[2])):
        block = blocks[edge['target']]
        require(block['params'] == block['ops'] == [], 'terminal block shape')
        require(block['term'] == {'op': 'return', 'value': expected}, 'wrong predecessor return value')

    require(len(main['blocks']) == 1, 'main block inventory')
    body = main['blocks'][0]
    require(body['id'] == main['entry'] and body['params'] == [], 'main entry shape')
    values, call_id = {}, None
    for op in body['ops']:
        i = op['id']
        require(type(i) is int and i >= 0 and i not in values and i != call_id, 'duplicate main value')
        if op['op'] == 'ConstantBool':
            require(op['type'] == 'bool' and type(op['boolean']) is bool, 'Boolean constant')
            values[i] = ('bool', op['boolean'])
        elif op['op'] == 'ConstantI64':
            require(op['type'] == 'int' and op['integer'] in ('42', '7'), 'integer constant')
            values[i] = ('int', int(op['integer']))
        elif op['op'] == 'Call':
            require(call_id is None and op['type'] == 'int' and op['target'] == 'pick', 'call target')
            require([values[a] for a in op['args']] == [('bool', flag), ('int', 42), ('int', 7)], 'call operand order or type')
            call_id = i
        else:
            raise AssertionError('unexpected main operation')
    require(call_id is not None and body['term'] == {'op': 'return', 'value': call_id}, 'main must return call')


def fixture(flag):
    def block(id_, ops, term):
        return {'id': id_, 'params': [], 'ops': ops, 'term': term}
    def ret(i):
        return {'op': 'return', 'value': i}
    def edge(id_):
        return {'target': id_, 'args': []}
    pick = {'name': 'pick', 'params': ['bool', 'int', 'int'], 'ret': 'int', 'entry': 'entry',
            'blocks': [block('entry', [{'id': i+10, 'op': 'Argument', 'type': t, 'integer': str(i)}
                                       for i, t in enumerate(['bool', 'int', 'int'])],
                             {'op': 'branch', 'condition': 10, 'yes': edge('b1'), 'no': edge('b2')}),
                       block('b1', [], ret(11)), block('b2', [], ret(12))]}
    main = {'name': 'main', 'params': [], 'ret': 'int', 'entry': 'entry',
            'blocks': [block('entry', [{'id': 20, 'op': 'ConstantBool', 'type': 'bool', 'boolean': flag},
                                       {'id': 21, 'op': 'ConstantI64', 'type': 'int', 'integer': '42'},
                                       {'id': 22, 'op': 'ConstantI64', 'type': 'int', 'integer': '7'},
                                       {'id': 23, 'op': 'Call', 'type': 'int', 'target': 'pick', 'args': [20, 21, 22]}], ret(23))]}
    return {'functions': [pick, main]}


class OracleTests(unittest.TestCase):
    def test_two_fixtures_and_mutations(self):
        rejected = 0
        for flag in (False, True):
            original = fixture(flag)
            check_terminal_phi_receipt(original, flag)
            for mutation in range(10):
                doc = copy.deepcopy(original)
                pick, main = doc['functions']
                entry, yes, no = pick['blocks']
                body = main['blocks'][0]
                if mutation == 0:
                    entry['term']['condition'] = 11
                elif mutation == 1:
                    yes['term']['value'], no['term']['value'] = no['term']['value'], yes['term']['value']
                elif mutation == 2:
                    no['term']['value'] = yes['term']['value']
                elif mutation == 3:
                    entry['term']['yes'], entry['term']['no'] = entry['term']['no'], entry['term']['yes']
                elif mutation == 4:
                    body['ops'][0]['boolean'] = not flag
                elif mutation == 5:
                    body['ops'][0]['boolean'] = int(flag)
                elif mutation == 6:
                    body['ops'][3]['args'] = [20, 22, 21]
                elif mutation == 7:
                    body['term']['value'] = 21
                elif mutation == 8:
                    body['ops'][3]['target'] = 'main'
                else:
                    entry['ops'][2]['id'] = 11
                with self.assertRaises(AssertionError):
                    check_terminal_phi_receipt(doc, flag)
                rejected += 1
        self.assertEqual(rejected, 20)
        print('TERMINAL_PHI_ORACLE_CONTROLS positive=2 mutations=20')


if __name__ == '__main__':
    unittest.main()
