# Tests for the Ruby scene DSL, against the real b1u binary.
#   ruby tools/scene-dsl/test_scene_dsl.rb   (B1U_BIN=bin/b1u, TMPDIR for scratch files)
require_relative 'b1u_scene'
require 'tmpdir'
require 'digest'

$pass = 0
$fail = 0
def check(what)
  ok = begin
    yield
  rescue StandardError => e
    puts "  FAIL #{what}: #{e.class}: #{e.message}"
    $fail += 1
    return
  end
  if ok
    $pass += 1
    puts "  ok   #{what}"
  else
    $fail += 1
    puts "  FAIL #{what}"
  end
end

B = ENV.fetch('B1U_BIN', 'bin/b1u')

def render(dir, name, *args)
  out = File.join(dir, "#{name}.png")
  system(B, 'render', *args, '-w', '160', '-h', '90', '-o', out, out: File::NULL, err: File::NULL) or raise "render #{name} failed"
  Digest::SHA256.file(out).hexdigest
end

puts '[Ruby scene DSL]'
Dir.mktmpdir('b1u-dsl', ENV['TMPDIR']) do |dir|
  prompt = 'a forest path with stone ruins anime'
  check('an untouched scene renders bit-identically to its prompt') do
    s = B1U.scene(prompt, seed: 7)
    s.write(File.join(dir, 'same.b1s'))
    render(dir, 'same', '--scene', File.join(dir, 'same.b1s')) == render(dir, 'prompt', prompt, '--seed', '7')
  end

  check('a parameter override reaches the renderer (and changes the frame)') do
    s = B1U.scene(prompt, seed: 7) { param 'pal.sun', 2.8, 1.0, 0.4 }
    path = s.write(File.join(dir, 'sun.b1s'))
    listed = IO.popen([B, 'params', '--scene', path], err: File::NULL, &:read)
    listed.lines.any? { |l| l.start_with?('param pal.sun') && l.include?('2.8,1,0.4') && l.include?('overridden') } &&
      render(dir, 'sun', '--scene', path) != render(dir, 'prompt2', prompt, '--seed', '7')
  end

  check('named materials and objects compose a new 3D scene that renders') do
    s = B1U.scene('three marble pillars in a misty forest', seed: 3) do
      gold = material :gold, albedo: [1.0, 0.78, 0.34], rough: 0.25, metal: 1
      5.times { |i| object shape: :sphere, pos: [i * 1.5 - 3, 0.6, -6], size: [0.45, 0, 0], mat: gold }
    end
    path = s.write(File.join(dir, 'gold.b1s'))
    base = B1U.scene('three marble pillars in a misty forest', seed: 3).write(File.join(dir, 'base.b1s'))
    s.objs.size == B1U.scene('three marble pillars in a misty forest', seed: 3).objs.size + 5 &&
      render(dir, 'gold', '--scene', path) != render(dir, 'base', '--scene', base)
  end

  check('a material name that does not exist is an error (the C reader would fall back to 0)') do
    begin
      B1U.scene('three marble pillars in a misty forest', seed: 3) { object shape: :cube, pos: [0, 0, 0], size: [1, 1, 1], mat: :nope }
      false
    rescue B1U::Error
      true
    end
  end

  check('an unknown scene field is an error, as in the C parser') do
    begin
      B1U.scene(prompt, seed: 7) { set :no_such_field, 1 }
      false
    rescue B1U::Error
      true
    end
  end
end
puts "\nscene dsl: #{$pass} passed, #{$fail} failed"
exit($fail.zero? ? 0 : 1)
