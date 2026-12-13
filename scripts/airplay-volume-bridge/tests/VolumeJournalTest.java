package ya.station.airplay.volume;
import java.io.*;
import java.nio.file.*;
public final class VolumeJournalTest {
 public static void main(String[] args)throws Exception{
  File dir=Files.createTempDirectory("volume-journal-test").toFile();File f=new File(dir,"errors.log");
  try{
   for(int i=0;i<500;i++)VolumeDiagnostics.append(f,"reason=test "+new String(new char[700]).replace('\0','x'));
   File previous=new File(f.getPath()+".previous");
   if(f.length()>65536||previous.length()>65536||previous.length()==0||dir.list().length!=2)throw new AssertionError("rotation bounds");
   VolumeDiagnostics.append(f,"one\ntwo\rthree");
   if(!new String(Files.readAllBytes(f.toPath()),"UTF-8").endsWith("one two three\n"))throw new AssertionError("single line");
   System.out.println("PASS journal: two files, 64 KiB each, rotation, single-line records");
  }finally{for(File entry:dir.listFiles())entry.delete();dir.delete();}
 }
}
