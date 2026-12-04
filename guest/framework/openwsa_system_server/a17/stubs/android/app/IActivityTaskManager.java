package android.app;

public interface IActivityTaskManager {
    void setFocusedTask(int taskId) throws android.os.RemoteException;
    boolean removeTask(int taskId) throws android.os.RemoteException;
}
