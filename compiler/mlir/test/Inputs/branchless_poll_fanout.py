"""Print the branchless_poll fixture with a fanout wider than one dirty word.

The DUT interface matches branchless_poll.mlir: a second child instance and 66
padded comb outputs make the instance results and one shared comb value fan out
across a 64-comb boundary; the padded outputs are not checked.
"""

import sys

FANOUT = 66
METRICS = ('{"ast_node_count":1,"collection_count":0,"collection_instance_count":0,'
           '"estimated_inline_cost":1,"hardware_call_count":0,"instance_count":0,'
           '"loop_count":0,"module_call_count":0,"module_family_collection_count":0,'
           '"repeated_body_clusters":[],"source_loc":1,"state_alloc_count":0,'
           '"state_call_count":0}').replace('"', '\\"')
ATTRS = ('pyc.params = "{}", pyc.kind = "module", pyc.inline = "false",'
         ' pyc.value_params = [], pyc.value_param_types = [],'
         f' pyc.struct.metrics = "{METRICS}", pyc.struct.collections = "[]"')
CHILD = '''  func.func @{name}(%a: i8, %mask: i8) -> i8 attributes {{arg_names = ["a", "mask"], result_names = ["out"], pyc.base = "{name}", {attrs}}} {{
    %v1 = pyc.{op} %a, %mask : i8, i8 -> i8
    func.return %v1 : i8
  }}
'''
TOP = '''  func.func @branchless_poll(%a: i8, %mask: i8, %bias: i8) -> ({pad_types}) attributes {{arg_names = ["a", "mask", "bias"], result_names = ["child_out", "result", "mirror", "extra_a", "extra_b", {pad_names}], pyc.base = "branchless_poll", {attrs}}} {{
    %child = pyc.instance %a, %mask {{callee = @branchless_child, name = "u_child"}} : (i8, i8) -> i8
    %other = pyc.instance %mask, %a {{callee = @branchless_or, name = "u_other"}} : (i8, i8) -> i8
    %child_out = pyc.alias %child {{pyc.name = "child_out"}} : i8
    %bias_1 = pyc.alias %bias {{pyc.name = "bias__branchless_poll"}} : i8
    %mirror = pyc.xor %child_out, %bias_1 : i8, i8 -> i8
    %result = pyc.and %mirror, %bias_1 : i8, i8 -> i8
    %fan = pyc.xor %child_out, %other : i8, i8 -> i8'''
PAD = '''    %f{j} = pyc.comb(%child_out, %other, %fan) : (i8, i8, i8) -> i8 {{
    ^bb0(%lhs: i8, %rhs: i8, %s: i8):
      %k{j} = pyc.constant {j} : i8
      %x{j} = pyc.xor %lhs, %rhs : i8, i8 -> i8
      %y{j} = pyc.xor %x{j}, %s : i8, i8 -> i8
      %z{j} = pyc.add %y{j}, %k{j} : i8, i8 -> i8
      pyc.yield %z{j} : i8
    }}'''


def main():
    pads = ', '.join(f'%f{j}' for j in range(FANOUT))
    out = ['module attributes {pyc.top = @branchless_poll, pyc.frontend.contract = "pycircuit"} {']
    out.append(CHILD.format(name='branchless_child', op='and', attrs=ATTRS))
    out.append(CHILD.format(name='branchless_or', op='or', attrs=ATTRS))
    out.append(TOP.format(attrs=ATTRS, pad_types=', '.join(['i8'] * (5 + FANOUT)),
                          pad_names=', '.join(f'"o{j}"' for j in range(FANOUT))))
    out += [PAD.format(j=j) for j in range(FANOUT)]
    out.append('    func.return %child, %result, %mirror, %child_out, %result, '
               + pads + ' : ' + ', '.join(['i8'] * (5 + FANOUT)))
    out.append('  }')
    out.append('}')
    sys.stdout.write('\n'.join(out) + '\n')


if __name__ == '__main__':
    main()
