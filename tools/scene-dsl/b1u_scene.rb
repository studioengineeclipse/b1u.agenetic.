# B1U scene DSL (Ruby): compose .b1s scenes in code -- loops, variations, named materials --
# starting from what a prompt compiles to.
#
#   require_relative 'b1u_scene'
#   scene = B1U.scene("three marble pillars in a misty forest", seed: 3) do
#     set :sky_zenith, [0.05, 0.10, 0.30]      # a dusk sky (the colours rule over the `sky` name)
#     set :sky_horizon, [0.95, 0.45, 0.25]
#     gold = material :gold, albedo: [1.0, 0.78, 0.34], rough: 0.25, metal: 1
#     5.times { |i| object shape: :sphere, pos: [i * 1.6 - 3.2, 1.2, 4], size: [0.6, 0, 0], mat: gold }
#   end
#   scene.write("dusk.b1s")                   # then: b1u render --scene dusk.b1s
#
# The base scene comes from `b1u scene PROMPT` (the C compiler's own output), so every field
# the DSL does not touch is exactly what the prompt gives: an unchanged scene renders
# bit-identically to the prompt. Fields are checked against the base scene (an unknown field
# is an error here, as it is in the C parser), and materials are referred to by name: an
# object naming a material that does not exist is an error, where the C reader would silently
# fall back to material 0.
module B1U
  class Error < StandardError; end

  class Scene
    attr_reader :fields, :params, :mats, :objs, :figs

    def self.from_prompt(prompt, seed: nil, b1u: ENV.fetch('B1U_BIN', 'bin/b1u'))
      args = [b1u, 'scene', prompt]
      args += ['--seed', seed.to_s] if seed
      out = IO.popen(args, err: File::NULL, &:read)
      raise Error, "b1u scene failed for #{prompt.inspect}" unless $?.success?
      parse(out)
    end

    def self.parse(text)
      s = new
      text.each_line do |raw|
        line = raw.chomp
        next if line.strip.empty? || line.start_with?('#')
        key, rest = line.split(/\s+/, 2)
        rest ||= ''
        case key
        when 'b1u-scene' then next
        when 'mat' then s.mats << { name: "mat#{s.mats.size}", kv: kv(rest) }
        when 'obj' then s.objs << kv(rest)
        when 'fig' then s.figs << kv(rest)
        when 'param'
          name, vals = rest.split(/\s+/, 2)
          s.params[name] = vals.to_s.split(',').map(&:strip)
        else s.fields[key] = rest
        end
      end
      s
    end

    def self.kv(rest)
      rest.split(/\s+/).each_with_object({}) do |pair, h|
        k, v = pair.split('=', 2)
        h[k] = v
      end
    end

    def initialize
      @fields = {}
      @params = {}
      @mats = []
      @objs = []
      @figs = []
    end

    # a scene field, as the C compiler names it (see `b1u scene`); values: numbers, vectors
    # (arrays), symbols (enum names) or strings
    def set(key, value)
      key = key.to_s
      raise Error, "unknown scene field '#{key}'" unless @fields.key?(key)
      @fields[key] = Scene.fmt(value, quote: @fields[key].start_with?('"'))
      self
    end

    def get(key)
      @fields.fetch(key.to_s) { raise Error, "unknown scene field '#{key}'" }
    end

    # a named override (PAINT palette/light/grading, ...): 1-4 numbers
    def param(name, *values)
      raise Error, "param #{name}: 1-4 numbers" unless (1..4).cover?(values.size) && values.all? { |v| v.is_a?(Numeric) }
      @params[name.to_s] = values.map { |v| Scene.num(v) }
      self
    end

    # a material; returns its name for use by objects
    def material(name, albedo:, rough: 0.5, metal: 0, emit: 0, pattern: :solid, pattern_scale: 1, albedo2: nil)
      name = name.to_s
      raise Error, "material '#{name}' exists" if @mats.any? { |m| m[:name] == name }
      raise Error, 'at most 16 materials' if @mats.size >= 16
      albedo2 ||= albedo.map { |c| c * 0.35 }
      @mats << { name: name, kv: { 'albedo' => Scene.fmt(albedo), 'albedo2' => Scene.fmt(albedo2),
                                   'rough' => Scene.num(rough), 'metal' => Scene.num(metal), 'emit' => Scene.num(emit),
                                   'pattern_scale' => Scene.num(pattern_scale), 'pattern' => pattern.to_s } }
      name
    end

    # an object; mat: a material name (or a base material's index)
    def object(shape:, pos:, size:, mat:, rot: [0, 0, 0], **more)
      idx = mat.is_a?(Integer) ? mat : @mats.index { |m| m[:name] == mat.to_s }
      raise Error, "object: no material '#{mat}' (have: #{@mats.map { |m| m[:name] }.join(', ')})" if idx.nil? || idx >= @mats.size
      raise Error, 'at most 64 objects' if @objs.size >= 64
      o = { 'shape' => shape.to_s, 'pos' => Scene.fmt(pos), 'size' => Scene.fmt(size), 'rot' => Scene.fmt(rot),
            'pivot' => Scene.fmt(pos), 'mat' => idx.to_s }
      more.each { |k, v| o[k.to_s] = Scene.fmt(v) }
      @objs << o
      self
    end

    def to_s
      out = +"b1u-scene 1\n"
      @fields.each { |k, v| out << "#{k} #{v}\n" }
      @params.each { |k, v| out << "param #{k} #{v.join(',')}\n" }
      @mats.each { |m| out << "mat #{m[:kv].map { |k, v| "#{k}=#{v}" }.join(' ')}\n" }
      @objs.each { |o| out << "obj #{o.map { |k, v| "#{k}=#{v}" }.join(' ')}\n" }
      @figs.each { |f| out << "fig #{f.map { |k, v| "#{k}=#{v}" }.join(' ')}\n" }
      out
    end

    def write(path)
      File.write(path, to_s)
      path
    end

    def self.num(v)
      v.is_a?(Integer) ? v.to_s : format('%.9g', v)
    end

    def self.fmt(v, quote: false)
      case v
      when Array then v.map { |x| num(x) }.join(',')
      when Numeric then num(v)
      when Symbol then v.to_s
      else quote ? "\"#{v.to_s.gsub('"', '\"')}\"" : v.to_s
      end
    end
  end

  def self.scene(prompt, seed: nil, **opts, &blk)
    s = Scene.from_prompt(prompt, seed: seed, **opts)
    s.instance_eval(&blk) if blk
    s
  end
end
