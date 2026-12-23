"""fmu-grpc build | list: gateway FMUs from .proto files or from the reflection of a live server."""

import argparse
import logging
import sys

from .descriptors import GeneratorError, from_proto, from_reflection
from .fmu import describe, write
from .model import Options, build


def _array_size(text):
    """N (default size) or NAME=N (size of the arrays of one repeated field)."""
    name, _, size = text.rpartition("=")
    try:
        return name, int(size)
    except ValueError:
        raise argparse.ArgumentTypeError(f"bad array size {text!r} (N or NAME=N)") from None


def _parser():
    parser = argparse.ArgumentParser(prog="fmu-grpc", description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)

    def common(command):
        source = command.add_mutually_exclusive_group(required=True)
        source.add_argument("--proto", nargs="+", metavar="FILE", help=".proto files of the services")
        source.add_argument("--reflection", metavar="HOST:PORT", help="live server with the reflection service")
        command.add_argument("-I", "--include", action="append", default=[], metavar="DIR",
                             help="import directory of the .proto files (default: their directories)")
        command.add_argument("--target", metavar="HOST:PORT",
                             help="start value of grpc.target (default: the reflection server, else localhost:50051)")
        command.add_argument("--tls", action="store_true", help="secure channel (reflection and grpc.tls)")
        command.add_argument("--deadline", type=float, default=5.0, metavar="S",
                             help="start value of grpc.deadline in seconds, 0: none (default: 5)")
        command.add_argument("--service", action="append", default=[], metavar="NAME",
                             help="expose only these services (repeatable)")
        command.add_argument("--method", action="append", default=[], metavar="SERVICE.METHOD",
                             help="expose only these methods (repeatable)")
        command.add_argument("--async", dest="asynchronous", action="append", default=[], metavar="SERVICE.METHOD",
                             help="asynchronous method (repeatable, 'all' for every method)")
        command.add_argument("--array-size", type=_array_size, action="append", default=[], metavar="[NAME=]N",
                             help="size of the arrays of the repeated fields (default 16); NAME=N for one field, "
                                  "NAME being its variable, e.g. Atmosphere.Forecast.response.temperatures")
        command.add_argument("--depth", type=int, default=4, help="maximum nesting of the messages (default 4)")

    build_command = commands.add_parser("build", help="generate a gateway FMU")
    common(build_command)
    build_command.add_argument("-o", "--output", required=True, metavar="FMU", help="FMU to write")
    build_command.add_argument("--model-name", help="model name (default: name of the FMU)")
    list_command = commands.add_parser("list", help="show the variables of the gateway without writing it")
    common(list_command)
    return parser


def main(argv=None):
    args = _parser().parse_args(argv)
    logging.basicConfig(format="%(levelname)s: %(message)s", level=logging.INFO)
    options = Options(target=args.target or args.reflection or "localhost:50051", deadline=args.deadline,
                      tls=args.tls, services=args.service, methods=args.method, asynchronous=args.asynchronous,
                      depth=args.depth)
    for name, size in args.array_size:
        if name:
            options.array_sizes[name] = size
        else:
            options.array_size = size
    try:
        if args.proto:
            descriptor_set = from_proto(args.proto, args.include)
        else:
            descriptor_set = from_reflection(args.reflection, tls=args.tls)
        gateway = build(descriptor_set, options)
        if args.command == "list":
            print(describe(gateway))
        else:
            filename = write(gateway, args.output, model_name=args.model_name)
            logging.info("%s: %d methods, %d variables", filename, len(gateway.methods), len(gateway.variables) + 1)
    except GeneratorError as e:
        logging.error("%s", e)
        sys.exit(1)


if __name__ == "__main__":
    main()
