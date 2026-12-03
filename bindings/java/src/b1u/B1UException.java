package b1u;

/** a failure reported by the B1U library, with its message */
public final class B1UException extends RuntimeException {
    private static final long serialVersionUID = 1L;

    public B1UException(String message) {
        super(message);
    }
}
